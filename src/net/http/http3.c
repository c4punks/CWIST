/**
 * @file http3.c
 * @brief lsquic/BoringSSL-based HTTP/3 server for CWIST.
 *
 * Implements a full HTTP/3 server using LiteSpeed's lsquic library
 * linked statically against BoringSSL.  Handles QUIC transport,
 * QPACK, and HTTP/3 framing per RFC 9114.
 */

#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#elif !defined(__FreeBSD__) && !defined(__NetBSD__) && !defined(__OpenBSD__) && \
    !defined(__DragonFly__)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif
#include <cwist/net/http/http3.h>
#include <cwist/net/http/http2.h>
#include <cwist/net/http/async.h>
#include <cwist/core/log.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/core/seq/seq.h>
#include <cwist/sys/err/cwist_err.h>
#include <cwist/sys/app/shutdown.h>
#include <ttak/timing/timing.h>
#include <ttak/async/sched.h>
#include "http_header_internal.h"
#include "tls_chain.h"
#include "h3_hdr_out.h"
#include "http3_global.h"
#include "async_internal.h"
#include "tls_info.h"
#include "path_decode.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <poll.h>
#include <pthread.h>
#ifdef __linux__
#include <sys/epoll.h>
#include <sys/eventfd.h>
#endif
#include <ctype.h>
#include <strings.h>
#include <inttypes.h>

#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/bn.h>
#include <openssl/rand.h>
#include <openssl/hmac.h>

#include <lsquic.h>
/* WebTransport server backends (CWIST_WEBTRANSPORT=server, see Makefile):
 *  - CWIST_WT_SESSION_API: lsquic's WebTransport session API (lsquic_wt.h,
 *    LSQUIC PR #629). Sessions, peer and local uni/bidi streams, datagrams.
 *  - CWIST_WT_STOCK_LSQUIC: the client-bidi-stream support stock lsquic
 *    ships (LSQUIC_WEBTRANSPORT_SERVER_SUPPORT, draft-02 SETTINGS). Sessions,
 *    peer-opened bidi streams and datagrams; stock lsquic cannot open server
 *    streams and drops peer uni streams, so those calls return -1. */
#ifdef CWIST_WEBTRANSPORT_SERVER
#ifdef CWIST_HAVE_LSQUIC_WT
#include <lsquic_wt.h>
#define CWIST_WT_SESSION_API 1
#elif LSQUIC_WEBTRANSPORT_SERVER_SUPPORT
#define CWIST_WT_STOCK_LSQUIC 1
#else
#error "CWIST_WEBTRANSPORT_SERVER needs lsquic_wt.h or LSQUIC_WEBTRANSPORT_SERVER_SUPPORT"
#endif
#endif
#include <lsxpack_header.h>

/* BSD sockets do not universally provide MSG_DONTWAIT.  The UDP socket is
 * configured non-blocking before lsquic can emit packets, so no flag is
 * needed on platforms that omit it. */
#ifndef MSG_DONTWAIT
#define MSG_DONTWAIT 0
#endif

/* ECN ancillary data is optional across supported socket implementations. */
#if defined(CMSG_SPACE) && defined(CMSG_FIRSTHDR) && defined(CMSG_NXTHDR) && defined(IP_TOS)
#define CWIST_H3_HAVE_ECN_CMSG 1
#endif

/* ------------------------------------------------------------------ */
/* Globals                                                            */
/* ------------------------------------------------------------------ */

static pthread_mutex_t g_h3_global_mtx = PTHREAD_MUTEX_INITIALIZER;
static int g_h3_global_ref = 0;

/**
 * @brief Take a process-wide reference on the lsquic global state.
 * Initializes lsquic on the first reference; later calls only bump the
 * reference count.  Thread-safe via @ref g_h3_global_mtx.
 */
void cwist_h3_global_acquire(void) {
    pthread_mutex_lock(&g_h3_global_mtx);
    if (g_h3_global_ref == 0) {
        lsquic_global_init(LSQUIC_GLOBAL_CLIENT | LSQUIC_GLOBAL_SERVER);
    }
    g_h3_global_ref++;
    pthread_mutex_unlock(&g_h3_global_mtx);
}

/**
 * @brief Release a reference taken by cwist_h3_global_acquire().
 * Runs lsquic_global_cleanup() when the last reference is dropped.
 * Thread-safe; safe to call with no matching init (no-op).
 */
void cwist_h3_global_release(void) {
    pthread_mutex_lock(&g_h3_global_mtx);
    if (g_h3_global_ref > 0) {
        g_h3_global_ref--;
        if (g_h3_global_ref == 0) {
            lsquic_global_cleanup();
        }
    }
    pthread_mutex_unlock(&g_h3_global_mtx);
}

/* ------------------------------------------------------------------ */
/* Internal stream context                                            */
/* ------------------------------------------------------------------ */

/* RFC 9114 Section 4.3.1 request pseudo-header tracking (bitmask) */
#define H3_PSEUDO_METHOD 0x01u
#define H3_PSEUDO_SCHEME 0x02u
#define H3_PSEUDO_PATH 0x04u
#define H3_PSEUDO_AUTHORITY 0x08u
#define H3_PSEUDO_PROTOCOL 0x10u

typedef struct h3_stream_ctx {
    /* Must stay the first member and NULL. Once a WebTransport session
     * exists on a connection, lsquic's WT layer installs a connection-wide
     * "stream committed" hook (wt_on_stream_committed in lsquic_wt.c) that
     * reads every stream's context as its own struct wt_stream_ctx, whose
     * first member is the session pointer, and follows it when non-NULL.
     * Any ordinary request stream whose FIN is acked after the session
     * opened would otherwise be dereferenced as a session (SIGSEGV). */
    void *wt_ctx_guard;
    lsquic_stream_t *stream;
    cwist_http_request *req;
    cwist_http_response *res;
    char *body;
    size_t body_len;
    size_t body_cap;
    int headers_done;
    int response_ready;
    int write_state; /* 0=headers, 1=body, 2=done */
    size_t body_sent;
    uint8_t recv_xor; /* running XOR of received body bytes */
    uint8_t send_xor; /* running XOR of sent body bytes */
    int sequenced_data; /* X-CWIST-Sequenced-Data: 1 request body */
    unsigned char *seq_buf;
    size_t seq_len;
    size_t seq_cap;
    cwist_seq_assembler_t *body_assembler;
    unsigned pseudo_seen;    /* H3_PSEUDO_* bits seen so far */
    int seen_regular_header; /* a non-pseudo header already arrived */
    int is_connect;          /* :method CONNECT */
    int saw_empty_path;      /* :path arrived with a zero-length value */
    int invalid_path;
    int expectation_failed;
    int malformed;           /* RFC 9114 Section 4.3.1 violation */
    bool has_content_length; /* content-length was present and valid */
    int early_seen;          /* stream observed activity before handshake completed */
#ifdef CWIST_WEBTRANSPORT_SERVER
    int is_webtransport; /* extended CONNECT with :protocol webtransport */
    int wt_taken;
#endif
#ifdef CWIST_WT_SESSION_API
    int is_dgram_channel; /* extended CONNECT with :protocol cwist-datagram */
    int dgc_taken;        /* stream is this connection's datagram channel */
#endif
#ifdef CWIST_WT_STOCK_LSQUIC
    int wt_dispatched;                  /* session handler already ran */
    struct cwist_wt_handle *wt_session; /* CONNECT stream: accepted session */
    struct cwist_wt_handle *wt_stream;  /* stream is a peer-opened WT bidi */
#endif
    struct cwist_h3_pending *pending; /* set while the handler's response is deferred */
    struct cwist_h3_sse_handle *sse_handle; /* set while live SSE owns this stream */
    struct h3_conn_ctx *conn_ctx;     /* owning connection; outlives the stream */
    size_t body_charged;              /* body_cap charged to conn_ctx->body_bytes */
} h3_stream_ctx_t;
_Static_assert(offsetof(h3_stream_ctx_t, wt_ctx_guard) == 0, "wt_ctx_guard must be first");

/* ------------------------------------------------------------------ */
/* Per-connection context                                             */
/* ------------------------------------------------------------------ */

/* One queued outgoing datagram (see h3_conn_ctx_t::dgram_head below). */
typedef struct h3_dgram_node {
    struct h3_dgram_node *next;
    size_t len;
    int unchecked; /* queued off the engine thread: size not yet checked */
    unsigned char data[];
} h3_dgram_node_t;

/* lsquic_conn_set_ctx()'s payload for every connection this stream_if
 * services. Previously every connection shared the single, unlocked
 * cwist_http3_context pointer directly, which put datagram state
 * (g_h3_dgram) in a process-wide global: one connection's pending
 * datagram could be freed/overwritten by a concurrent send on a
 * different connection (double-free/UAF), with no lock protecting any
 * of it. This wrapper keeps the shared, read-mostly server config
 * (h3_ctx) reachable exactly as before while giving each connection its
 * own mutex-guarded outgoing-datagram queue. */
typedef struct h3_conn_ctx {
    cwist_http3_context *h3_ctx; /* shared server config, not owned here */
    pthread_mutex_t dgram_lock;
    h3_dgram_node_t *dgram_head;
    h3_dgram_node_t *dgram_tail;
#ifdef CWIST_WT_SESSION_API
    /* Datagram channel (see h3_dgc_accept): once the peer opens one, the
     * application's raw datagrams travel as RFC 9297 HTTP Datagrams bound
     * to this stream. Guarded by dgram_lock. */
    lsquic_stream_t *dgc_stream;
    h3_dgram_node_t *dgc_head;
    h3_dgram_node_t *dgc_tail;
#endif
#ifdef CWIST_WT_STOCK_LSQUIC
    struct cwist_wt_handle *wt_sessions; /* accepted sessions, engine thread only */
#endif
    uint16_t tls_group; /* key-exchange group, recorded at handshake done (0 = unknown) */
    int tls_early;      /* TLS handshake still open: requests are 0-RTT early data
                           (see h3_early_*); engine thread only */
    int tls_done;       /* SSL_CB_HANDSHAKE_DONE seen; engine thread only */
    unsigned early_requests; /* requests served from early data; engine thread only */
    size_t body_bytes;  /* request-body buffer bytes held by this connection's streams;
                           engine thread only */
    /* Datagram send bookkeeping (see cwist_http3_send_datagram()). */
    lsquic_conn_t *conn;           /* registry key */
    struct h3_conn_ctx *reg_next;  /* registry bucket chain */
    pthread_t owner;               /* engine thread that serves the connection */
    unsigned dgram_count;          /* queued datagrams, both queues; dgram_lock */
    size_t dgram_bytes;            /* their payload bytes; dgram_lock */
    int dgram_kick;                /* engine-thread kick posted; dgram_lock */
} h3_conn_ctx_t;

/* ------------------------------------------------------------------ */
/* Live-connection registry and outgoing datagram queues               */
/* ------------------------------------------------------------------ */

/* cwist_http3_send_datagram() takes a bare connection pointer from any
 * thread. lsquic connection state may only be touched on the engine thread,
 * and the connection may already be gone. Live connections are therefore
 * registered here (on_new_conn .. on_conn_closed): a send looks its
 * connection up under the bucket's stripe lock, which keeps the context
 * alive while it queues. A send on the engine thread arms lsquic directly;
 * a send from another thread posts a kick through the loop's async queue
 * and the engine thread arms lsquic (h3_dgram_kick()). A freed connection
 * whose address is reused by a new one is indistinguishable from it; such
 * a late send goes to the new connection instead of touching freed state. */
#define H3_REG_BUCKETS 1024u
#define H3_REG_STRIPES 64u
static h3_conn_ctx_t *g_h3_reg[H3_REG_BUCKETS];
static pthread_mutex_t g_h3_reg_lock[H3_REG_STRIPES];
static pthread_once_t g_h3_reg_once = PTHREAD_ONCE_INIT;

/* Per-connection cap on queued outgoing datagrams (both queues together):
 * a peer that stalls while the application keeps sending gets -1 from
 * cwist_http3_send_datagram() instead of unbounded memory. */
#define H3_DGRAM_QUEUE_MAX 1024u
#define H3_DGRAM_QUEUE_BYTES ((size_t)1024 * 1024)

static void h3_reg_init(void) {
    for (unsigned i = 0; i < H3_REG_STRIPES; i++) pthread_mutex_init(&g_h3_reg_lock[i], NULL);
}

static size_t h3_reg_bucket(const lsquic_conn_t *conn) {
    uint64_t h = (uint64_t)((uintptr_t)conn >> 4) * UINT64_C(0x9E3779B97F4A7C15);
    return (size_t)(h >> 54) & (H3_REG_BUCKETS - 1);
}

static pthread_mutex_t *h3_reg_lock_for(size_t bucket) {
    pthread_once(&g_h3_reg_once, h3_reg_init);
    return &g_h3_reg_lock[bucket & (H3_REG_STRIPES - 1)];
}

static void h3_reg_add(h3_conn_ctx_t *cc) {
    size_t b = h3_reg_bucket(cc->conn);
    pthread_mutex_t *lk = h3_reg_lock_for(b);
    pthread_mutex_lock(lk);
    cc->reg_next = g_h3_reg[b];
    g_h3_reg[b] = cc;
    pthread_mutex_unlock(lk);
}

static void h3_reg_remove(h3_conn_ctx_t *cc) {
    size_t b = h3_reg_bucket(cc->conn);
    pthread_mutex_t *lk = h3_reg_lock_for(b);
    pthread_mutex_lock(lk);
    for (h3_conn_ctx_t **pp = &g_h3_reg[b]; *pp; pp = &(*pp)->reg_next) {
        if (*pp == cc) {
            *pp = cc->reg_next;
            break;
        }
    }
    pthread_mutex_unlock(lk);
}

/* Find @p conn's context; the caller holds the stripe lock of its bucket. */
static h3_conn_ctx_t *h3_reg_find_locked(const lsquic_conn_t *conn, size_t bucket) {
    for (h3_conn_ctx_t *cc = g_h3_reg[bucket]; cc; cc = cc->reg_next) {
        if (cc->conn == conn) return cc;
    }
    return NULL;
}

/* Copy optional @p prefix followed by @p data into a single-allocation queue
 * node (raw malloc: nodes are queued by any thread and freed on the engine
 * thread, so no cwist_alloc scope owns them). */
static h3_dgram_node_t *h3_dgram_node_new_prefixed(const void *prefix, size_t prefix_len,
                                                   const void *data, size_t len) {
    if (len > SIZE_MAX - prefix_len || prefix_len + len > SIZE_MAX - sizeof(h3_dgram_node_t))
        return NULL;
    size_t total = prefix_len + len;
    h3_dgram_node_t *node = (h3_dgram_node_t *)malloc(sizeof(*node) + total);
    if (!node) return NULL;
    if (prefix_len > 0) memcpy(node->data, prefix, prefix_len);
    if (len > 0) memcpy(node->data + prefix_len, data, len);
    node->len = total;
    node->next = NULL;
    node->unchecked = 0;
    return node;
}

/* Free a chain of queue nodes. */
static void h3_dgram_free_list(h3_dgram_node_t *n) {
    while (n) {
        h3_dgram_node_t *next = n->next;
        free(n);
        n = next;
    }
}

/* Take @p n off the queue accounting; dgram_lock held. */
static void h3_dgram_unaccount_locked(h3_conn_ctx_t *cc, const h3_dgram_node_t *n) {
    cc->dgram_count--;
    cc->dgram_bytes -= n->len;
}

static bool h3_dgram_room_locked(const h3_conn_ctx_t *cc, size_t len) {
    return cc->dgram_count < H3_DGRAM_QUEUE_MAX && len <= H3_DGRAM_QUEUE_BYTES - cc->dgram_bytes;
}

static void h3_dgram_append_locked(h3_conn_ctx_t *cc, h3_dgram_node_t **head,
                                   h3_dgram_node_t **tail, h3_dgram_node_t *node) {
    if (*tail)
        (*tail)->next = node;
    else
        *head = node;
    *tail = node;
    cc->dgram_count++;
    cc->dgram_bytes += node->len;
}

/* Engine thread: datagrams were queued from another thread. Raise the
 * minimum datagram size for them (dropping one the peer cannot take) and
 * ask lsquic to drain the queues. */
static void h3_dgram_kick(h3_conn_ctx_t *cc) {
    lsquic_conn_t *c = cc->conn;
    h3_dgram_node_t *drop = NULL;
    pthread_mutex_lock(&cc->dgram_lock);
    cc->dgram_kick = 0;
    h3_dgram_node_t **pp = &cc->dgram_head, *prev = NULL;
    while (*pp) {
        h3_dgram_node_t *n = *pp;
        if (n->unchecked) {
            n->unchecked = 0;
            if (n->len > lsquic_conn_get_min_datagram_size(c) &&
                lsquic_conn_set_min_datagram_size(c, n->len) != 0) {
                /* Over the peer's limit: unreliable, dropped whole. */
                *pp = n->next;
                if (cc->dgram_tail == n) cc->dgram_tail = prev;
                h3_dgram_unaccount_locked(cc, n);
                n->next = drop;
                drop = n;
                continue;
            }
        }
        prev = n;
        pp = &n->next;
    }
    if (cc->dgram_head) lsquic_conn_want_datagram_write(c, 1);
#ifdef CWIST_WT_SESSION_API
    if (cc->dgc_stream && cc->dgc_head) lsquic_stream_want_http_dg_write(cc->dgc_stream, 1);
#endif
    pthread_mutex_unlock(&cc->dgram_lock);
    h3_dgram_free_list(drop);
}

/* ------------------------------------------------------------------ */
/* 0-RTT tracking                                                     */
/* ------------------------------------------------------------------ */

/* With early data accepted, BoringSSL returns from the server handshake
 * before the client Finished arrives, lsquic reports the handshake done and
 * promotes the connection, and lsquic_conn_status() reads CONNECTED while
 * 0-RTT requests are served. So the replay guard needs its own signal:
 * TLS 1.3 says the handshake (and early data) ends with the client Finished,
 * which is when BoringSSL raises SSL_CB_HANDSHAKE_DONE.
 *
 * The info callback sees the SSL; request dispatch sees the connection, and
 * lsquic offers no way from a connection to its SSL. An SSL that enters
 * early data is still on its mini connection (no h3_conn_ctx_t yet), so it
 * is parked here until on_new_conn picks it up by matching
 * lsquic_ssl_to_conn(), which lsquic repoints at the full connection before
 * calling on_new_conn. Only SSLs that accepted early data are listed, so the
 * list is short and empty unless 0-RTT is in use. An entry also leaves the
 * list when its SSL is freed (SSL ex-data free callback). Entries record
 * their engine, and an entry's SSL is only touched by a thread running that
 * engine. */
typedef struct h3_early_ssl {
    SSL *ssl;
    lsquic_engine_t *engine;
    int done;
    int tls_group;
    struct h3_early_ssl *prev, *next;
} h3_early_ssl_t;

typedef struct h3_early_fail_engine {
    lsquic_engine_t *engine;
    unsigned int pending;
} h3_early_fail_engine_t;

typedef struct h3_early_fail_recent {
    lsquic_engine_t *engine;
    lsquic_conn_t *conn;
} h3_early_fail_recent_t;

#define H3_EARLY_FAIL_SLOTS 64
static pthread_mutex_t g_h3_early_lock = PTHREAD_MUTEX_INITIALIZER;
static h3_early_ssl_t *g_h3_early_head;
static _Atomic size_t g_h3_early_count;
static h3_early_fail_engine_t g_h3_early_fail_engines[H3_EARLY_FAIL_SLOTS];
static h3_early_fail_recent_t g_h3_early_fail_recent[H3_EARLY_FAIL_SLOTS];
static size_t g_h3_early_fail_recent_next;
static _Atomic size_t g_h3_early_fail_pending_total;
static _Atomic unsigned int g_h3_early_fail_overflow;
static _Atomic int g_h3_early_ex_fail;
static int g_h3_early_ex_idx = -1;
static pthread_once_t g_h3_early_once = PTHREAD_ONCE_INIT;
/* Ex-data value of an SSL whose handshake completed before its connection
 * had a context: BoringSSL still reports SSL_in_early_data() in the info
 * callbacks right after SSL_CB_HANDSHAKE_DONE, which must not park it. */
static char g_h3_early_done_marker;
#define H3_EARLY_DONE ((void *)&g_h3_early_done_marker)

/* Record a mini-connection tracking failure (OOM or SSL_set_ex_data failure).
 * Keyed by engine rather than conn pointer because lsquic promotes mini
 * connections to full connections at a different address before on_new_conn;
 * a circular dedup ring prevents repeated info callbacks on the same mini
 * connection from inflating the pending count without leaking slots. */
static void h3_early_note_fail(lsquic_conn_t *conn) {
    lsquic_engine_t *engine = conn ? lsquic_conn_get_engine(conn) : NULL;
    if (!engine) {
        atomic_fetch_add_explicit(&g_h3_early_fail_overflow, 1, memory_order_release);
        return;
    }
    pthread_mutex_lock(&g_h3_early_lock);
    for (size_t i = 0; i < H3_EARLY_FAIL_SLOTS; i++) {
        if (g_h3_early_fail_recent[i].engine == engine &&
            g_h3_early_fail_recent[i].conn == conn) {
            pthread_mutex_unlock(&g_h3_early_lock);
            return;
        }
    }
    g_h3_early_fail_recent[g_h3_early_fail_recent_next].engine = engine;
    g_h3_early_fail_recent[g_h3_early_fail_recent_next].conn = conn;
    g_h3_early_fail_recent_next = (g_h3_early_fail_recent_next + 1) % H3_EARLY_FAIL_SLOTS;

    size_t empty = H3_EARLY_FAIL_SLOTS;
    for (size_t i = 0; i < H3_EARLY_FAIL_SLOTS; i++) {
        if (g_h3_early_fail_engines[i].engine == engine) {
            g_h3_early_fail_engines[i].pending++;
            atomic_fetch_add_explicit(&g_h3_early_fail_pending_total, 1, memory_order_release);
            pthread_mutex_unlock(&g_h3_early_lock);
            return;
        }
        if (empty == H3_EARLY_FAIL_SLOTS && !g_h3_early_fail_engines[i].engine) empty = i;
    }
    if (empty < H3_EARLY_FAIL_SLOTS) {
        g_h3_early_fail_engines[empty].engine = engine;
        g_h3_early_fail_engines[empty].pending = 1;
        atomic_fetch_add_explicit(&g_h3_early_fail_pending_total, 1, memory_order_release);
        pthread_mutex_unlock(&g_h3_early_lock);
        return;
    }
    pthread_mutex_unlock(&g_h3_early_lock);
    atomic_fetch_add_explicit(&g_h3_early_fail_overflow, 1, memory_order_release);
}

static void h3_early_clear_fail(lsquic_conn_t *conn) {
    if (!conn || atomic_load_explicit(&g_h3_early_fail_pending_total, memory_order_acquire) == 0)
        return;
    pthread_mutex_lock(&g_h3_early_lock);
    for (size_t i = 0; i < H3_EARLY_FAIL_SLOTS; i++) {
        if (g_h3_early_fail_recent[i].conn == conn) {
            g_h3_early_fail_recent[i].engine = NULL;
            g_h3_early_fail_recent[i].conn = NULL;
        }
    }
    pthread_mutex_unlock(&g_h3_early_lock);
}

static void h3_early_clear_engine(lsquic_engine_t *engine) {
    if (!engine) return;
    pthread_mutex_lock(&g_h3_early_lock);
    for (size_t i = 0; i < H3_EARLY_FAIL_SLOTS; i++) {
        if (g_h3_early_fail_engines[i].engine == engine) {
            unsigned int pending = g_h3_early_fail_engines[i].pending;
            g_h3_early_fail_engines[i].engine = NULL;
            g_h3_early_fail_engines[i].pending = 0;
            if (pending > 0) {
                atomic_fetch_sub_explicit(&g_h3_early_fail_pending_total, pending,
                                          memory_order_relaxed);
            }
        }
        if (g_h3_early_fail_recent[i].engine == engine) {
            g_h3_early_fail_recent[i].engine = NULL;
            g_h3_early_fail_recent[i].conn = NULL;
        }
    }
    pthread_mutex_unlock(&g_h3_early_lock);
}

static bool h3_early_consume_fail(lsquic_conn_t *conn) {
    lsquic_engine_t *engine = conn ? lsquic_conn_get_engine(conn) : NULL;
    if (engine && atomic_load_explicit(&g_h3_early_fail_pending_total, memory_order_acquire) > 0) {
        bool found = false;
        pthread_mutex_lock(&g_h3_early_lock);
        for (size_t i = 0; i < H3_EARLY_FAIL_SLOTS; i++) {
            if (g_h3_early_fail_engines[i].engine == engine &&
                g_h3_early_fail_engines[i].pending > 0) {
                g_h3_early_fail_engines[i].pending--;
                atomic_fetch_sub_explicit(&g_h3_early_fail_pending_total, 1, memory_order_relaxed);
                if (g_h3_early_fail_engines[i].pending == 0) {
                    g_h3_early_fail_engines[i].engine = NULL;
                    for (size_t j = 0; j < H3_EARLY_FAIL_SLOTS; j++) {
                        if (g_h3_early_fail_recent[j].engine == engine) {
                            g_h3_early_fail_recent[j].engine = NULL;
                            g_h3_early_fail_recent[j].conn = NULL;
                        }
                    }
                }
                found = true;
                break;
            }
        }
        pthread_mutex_unlock(&g_h3_early_lock);
        if (found) return true;
    }
    unsigned int ovf = atomic_load_explicit(&g_h3_early_fail_overflow, memory_order_acquire);
    while (ovf > 0) {
        if (atomic_compare_exchange_weak_explicit(&g_h3_early_fail_overflow, &ovf, ovf - 1,
                                                  memory_order_acq_rel, memory_order_acquire))
            return true;
    }
    return false;
}

static void h3_early_unlink_locked(h3_early_ssl_t *e) {
    if (e->prev)
        e->prev->next = e->next;
    else
        g_h3_early_head = e->next;
    if (e->next) e->next->prev = e->prev;
    atomic_fetch_sub_explicit(&g_h3_early_count, 1, memory_order_relaxed);
}

/* SSL ex-data free callback: the SSL is going away. */
static void h3_early_ex_free(void *parent, void *ptr, CRYPTO_EX_DATA *ad, int index, long argl,
                             void *argp) {
    (void)parent, (void)ad, (void)index, (void)argl, (void)argp;
    h3_early_ssl_t *e = (h3_early_ssl_t *)ptr;
    if (!e || ptr == H3_EARLY_DONE) return;
    pthread_mutex_lock(&g_h3_early_lock);
    h3_early_unlink_locked(e);
    pthread_mutex_unlock(&g_h3_early_lock);
    cwist_free(e);
}

static void h3_early_ex_init(void) {
    g_h3_early_ex_idx = SSL_get_ex_new_index(0, NULL, NULL, NULL, h3_early_ex_free);
    if (g_h3_early_ex_idx < 0)
        atomic_store_explicit(&g_h3_early_ex_fail, 1, memory_order_release);
}

/* Drop @p ssl's entry, if it has one; with @p done, also mark the SSL so
 * that h3_early_note() never parks it again. */
static void h3_early_forget(SSL *ssl, bool done) {
    pthread_once(&g_h3_early_once, h3_early_ex_init);
    if (g_h3_early_ex_idx < 0) return;
    void *v = SSL_get_ex_data(ssl, g_h3_early_ex_idx);
    if (v == H3_EARLY_DONE) return;
    if (done || v) SSL_set_ex_data(ssl, g_h3_early_ex_idx, done ? H3_EARLY_DONE : NULL);
    h3_early_ssl_t *e = (h3_early_ssl_t *)v;
    if (!e) return;
    pthread_mutex_lock(&g_h3_early_lock);
    h3_early_unlink_locked(e);
    pthread_mutex_unlock(&g_h3_early_lock);
    cwist_free(e);
}

/* Info callback, engine thread: @p ssl is in early data. Mark its
 * connection, or park the SSL until its connection gets a context. */
static void h3_early_note(SSL *ssl, lsquic_conn_t *conn) {
    h3_conn_ctx_t *cc = (h3_conn_ctx_t *)lsquic_conn_get_ctx(conn);
    if (cc) {
        if (!cc->tls_done) cc->tls_early = 1;
        return;
    }
    pthread_once(&g_h3_early_once, h3_early_ex_init);
    if (g_h3_early_ex_idx < 0) {
        atomic_store_explicit(&g_h3_early_ex_fail, 1, memory_order_release);
        return;
    }
    if (SSL_get_ex_data(ssl, g_h3_early_ex_idx)) return;
    h3_early_ssl_t *e = (h3_early_ssl_t *)cwist_alloc(sizeof(*e));
    if (!e) {
        h3_early_note_fail(conn);
        return;
    }
    cwist_gc_scope_disown(e);
    e->ssl = ssl;
    e->engine = lsquic_conn_get_engine(conn);
    e->done = 0;
    e->tls_group = 0;
    e->prev = NULL;
    if (SSL_set_ex_data(ssl, g_h3_early_ex_idx, e) != 1) {
        h3_early_note_fail(conn);
        cwist_free(e);
        return;
    }
    pthread_mutex_lock(&g_h3_early_lock);
    e->next = g_h3_early_head;
    if (e->next) e->next->prev = e;
    g_h3_early_head = e;
    atomic_fetch_add_explicit(&g_h3_early_count, 1, memory_order_relaxed);
    pthread_mutex_unlock(&g_h3_early_lock);
}

/* on_new_conn, engine thread: whether @p conn's SSL was parked as being in
 * early data (and take it off the list). If SSL_CB_HANDSHAKE_DONE already
 * fired for the parked entry, sets *out_done = true and *out_group to the
 * negotiated key-exchange group. */
static bool h3_early_claim(lsquic_conn_t *conn, bool *out_done, int *out_group) {
    if (out_done) *out_done = false;
    if (out_group) *out_group = 0;
    if (atomic_load_explicit(&g_h3_early_ex_fail, memory_order_acquire) != 0) return true;
    if (atomic_load_explicit(&g_h3_early_count, memory_order_relaxed) != 0) {
        lsquic_engine_t *engine = lsquic_conn_get_engine(conn);
        SSL *found = NULL;
        bool done = false;
        int group = 0;
        pthread_mutex_lock(&g_h3_early_lock);
        for (h3_early_ssl_t *e = g_h3_early_head; e; e = e->next) {
            if (e->engine == engine && lsquic_ssl_to_conn(e->ssl) == conn) {
                found = e->ssl;
                done = (e->done != 0);
                group = e->tls_group;
                break;
            }
        }
        pthread_mutex_unlock(&g_h3_early_lock);
        if (found) {
            h3_early_forget(found, done);
            if (out_done) *out_done = done;
            if (out_group) *out_group = group;
            return true;
        }
    }
    if (h3_early_consume_fail(conn)) return true;
    return false;
}

/* Request bodies are buffered whole before dispatch, up to
 * CWIST_HTTP_MAX_BODY_SIZE per stream. QUIC flow control does not bound the
 * total (the server reads everything out of lsquic, which keeps returning
 * credit), so without a per-connection budget one client could hold
 * 256 streams x 10 MiB. A stream that would push its connection past this
 * gets 503 and its buffer is released. Sequenced bodies (x-cwist-sequenced-
 * data) are charged too: their wire-chunk buffer and the assembler's
 * reservation. */
#define H3_CONN_BODY_BUDGET ((size_t)32 * 1024 * 1024)

/* Charge @p n more buffered bytes of @p st to its connection's budget.
 * @return false (nothing charged) when that would exceed the budget. */
static bool h3_body_charge(h3_stream_ctx_t *st, size_t n) {
    if (st->conn_ctx) {
        if (n > H3_CONN_BODY_BUDGET - st->conn_ctx->body_bytes) return false;
        st->conn_ctx->body_bytes += n;
    }
    st->body_charged += n;
    return true;
}

/* Release what @p st has charged to its connection's body budget. */
static void h3_body_uncharge(h3_stream_ctx_t *st) {
    if (st->conn_ctx && st->body_charged) {
        st->conn_ctx->body_bytes -= st->body_charged;
    }
    st->body_charged = 0;
}

/* Free @p st's request-body buffers (plain and sequenced) and their share
 * of the budget. */
static void h3_body_release(h3_stream_ctx_t *st) {
    free(st->body);
    st->body = NULL;
    st->body_len = 0;
    st->body_cap = 0;
    free(st->seq_buf);
    st->seq_buf = NULL;
    st->seq_len = 0;
    st->seq_cap = 0;
    cwist_seq_assembler_destroy(st->body_assembler);
    st->body_assembler = NULL;
    h3_body_uncharge(st);
}

/* ------------------------------------------------------------------ */
/* Deferred responses (cwist_async_defer on the HTTP/3 path)          */
/* ------------------------------------------------------------------ */

/* Names a deferred stream across threads. refs: one held by the stream while
 * it waits, one by the in-flight cwist_async/queue node. st is read and
 * written on the engine thread only; on_close clears it when the stream dies
 * first, and the drain then discards the late completion. */
struct cwist_h3_pending {
    _Atomic int refs;
    h3_stream_ctx_t *st;
};

/* Cap per-stream buffered live SSE bytes waiting for QUIC flow control. */
#define CWIST_HTTP3_SSE_MAX_BUF ((size_t)4 * 1024 * 1024)

struct cwist_h3_sse_handle {
    _Atomic int refs;
    _Atomic int dead;
    _Atomic int kick_pending;
    struct cwist_h3_async_queue *q;
    h3_stream_ctx_t *st; /* engine-thread only; cleared in cwist_h3_on_close */
    pthread_mutex_t mu;
    char *buf;
    size_t buf_len;
    size_t buf_cap;
    size_t buf_sent;
    bool eof;
    bool head_only;
};

static struct cwist_h3_sse_handle *cwist_h3_sse_handle_acquire(struct cwist_h3_sse_handle *h) {
    if (h) atomic_fetch_add_explicit(&h->refs, 1, memory_order_relaxed);
    return h;
}

static void cwist_h3_sse_handle_release(struct cwist_h3_sse_handle *h) {
    if (!h) return;
    if (atomic_fetch_sub_explicit(&h->refs, 1, memory_order_acq_rel) != 1) return;
    if (h->q) cwist_h3_async_queue_release(h->q);
    cwist_free(h->buf);
    pthread_mutex_destroy(&h->mu);
    cwist_free(h);
}

typedef struct h3_async_node {
    struct cwist_h3_pending *p;
    cwist_http_request *req;
    cwist_http_response *send; /* response to transmit (final_res) */
    cwist_http_response *res;  /* handler's response */
    bool send_owned;           /* send came from respond_with */
    lsquic_conn_t *dgram_conn; /* datagram kick (no p/req/res): see h3_dgram_kick() */
    struct cwist_h3_sse_handle *sse_kick; /* live SSE write/close wake */
    bool sse_node;             /* allocated via cwist_alloc (free with cwist_free) */
    struct h3_async_node *next;
} h3_async_node;

/* One per server loop (engine thread). refs: one held by the loop, one per
 * in-flight cwist_async handle.
 *
 * Lock-free MPSC: producers push onto @c head with a CAS (a Treiber stack);
 * the engine thread takes the whole stack with one exchange and reverses it
 * into arrival order. Only a push onto an empty stack writes the wake fd, and
 * the drain reads the fd before taking the stack, so a push that lands after
 * the take always finds it empty and wakes the loop again. There is no
 * single-node pop, so no ABA. Close swaps in H3_ASYNC_CLOSED, which makes
 * every later push discard its node. The fds live until the last reference
 * goes, and every producer holds one, so waking needs no lock either. */
#define H3_ASYNC_CLOSED ((h3_async_node *)(uintptr_t)1)

struct cwist_h3_async_queue {
    int wake_rd;
    int wake_wr;
    _Atomic(h3_async_node *) head; /* newest first; H3_ASYNC_CLOSED after close */
    _Atomic int refs;
};

static struct cwist_h3_pending *h3_pending_new(h3_stream_ctx_t *st) {
    struct cwist_h3_pending *p = (struct cwist_h3_pending *)calloc(1, sizeof(*p));
    if (!p) return NULL;
    atomic_init(&p->refs, 1);
    p->st = st;
    return p;
}

struct cwist_h3_pending *cwist_h3_pending_acquire(struct cwist_h3_pending *p) {
    if (p) atomic_fetch_add_explicit(&p->refs, 1, memory_order_relaxed);
    return p;
}

void cwist_h3_pending_release(struct cwist_h3_pending *p) {
    if (p && atomic_fetch_sub_explicit(&p->refs, 1, memory_order_acq_rel) == 1) free(p);
}

static void h3_async_node_discard(h3_async_node *n) {
    if (n->sse_kick) cwist_h3_sse_handle_release(n->sse_kick);
    if (n->send_owned && n->send && n->send != n->res) cwist_http_response_destroy(n->send);
    if (n->res) cwist_http_response_destroy(n->res);
    if (n->req) cwist_http_request_destroy(n->req);
    cwist_h3_pending_release(n->p);
    if (n->sse_node) {
        cwist_free(n);
        return;
    }
    free(n);
}

static struct cwist_h3_async_queue *h3_async_queue_create(void) {
    struct cwist_h3_async_queue *q = (struct cwist_h3_async_queue *)calloc(1, sizeof(*q));
    if (!q) return NULL;
    q->wake_rd = -1;
    q->wake_wr = -1;
    atomic_init(&q->head, NULL);
    atomic_init(&q->refs, 1);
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
        free(q);
        return NULL;
    }
    return q;
}

struct cwist_h3_async_queue *cwist_h3_async_queue_acquire(struct cwist_h3_async_queue *q) {
    if (q) atomic_fetch_add_explicit(&q->refs, 1, memory_order_relaxed);
    return q;
}

void cwist_h3_async_queue_release(struct cwist_h3_async_queue *q) {
    if (!q || atomic_fetch_sub_explicit(&q->refs, 1, memory_order_acq_rel) != 1) return;
    if (q->wake_rd >= 0) close(q->wake_rd);
    if (q->wake_wr >= 0 && q->wake_wr != q->wake_rd) close(q->wake_wr);
    free(q);
}

static int h3_async_queue_push(struct cwist_h3_async_queue *q, h3_async_node *n);

static h3_async_node *h3_async_node_new(void) {
    h3_async_node *n = (h3_async_node *)calloc(1, sizeof(*n));
    return n;
}

int cwist_h3_async_queue_enqueue(struct cwist_h3_async_queue *q, struct cwist_h3_pending *p,
                                 cwist_http_request *req, cwist_http_response *send,
                                 cwist_http_response *res, bool send_owned) {
    h3_async_node *n = h3_async_node_new();
    if (!n) {
        if (send_owned && send && send != res) cwist_http_response_destroy(send);
        cwist_http_response_destroy(res);
        cwist_http_request_destroy(req);
        cwist_h3_pending_release(p);
        return -1;
    }
    n->p = p;
    n->req = req;
    n->send = send;
    n->res = res;
    n->send_owned = send_owned;
    return h3_async_queue_push(q, n);
}

/* Push @p n onto @p q and wake the loop; on failure @p n is discarded. */
static int h3_async_queue_push(struct cwist_h3_async_queue *q, h3_async_node *n) {
    if (!q) {
        h3_async_node_discard(n);
        return -1;
    }
    h3_async_node *old = atomic_load_explicit(&q->head, memory_order_relaxed);
    do {
        if (old == H3_ASYNC_CLOSED) {
            h3_async_node_discard(n);
            return -1;
        }
        n->next = old;
    } while (!atomic_compare_exchange_weak_explicit(&q->head, &old, n, memory_order_release,
                                                    memory_order_relaxed));
    if (!old) {
        /* First node since the last drain: the loop may be asleep. */
        uint64_t one = 1;
        ssize_t w = write(q->wake_wr, &one, sizeof(one));
        (void)w; /* EAGAIN: already readable */
    }
    return 0;
}

/* Loop exit: refuse later completions and drop everything still queued. */
static void h3_async_queue_close(struct cwist_h3_async_queue *q) {
    h3_async_node *list = atomic_exchange_explicit(&q->head, H3_ASYNC_CLOSED, memory_order_acq_rel);
    if (list == H3_ASYNC_CLOSED) return;
    while (list) {
        h3_async_node *next = list->next;
        h3_async_node_discard(list);
        list = next;
    }
}

/* Engine thread: attach finished responses to their streams and ask lsquic
 * to write them. Streams that closed meanwhile drop their completion. */
static void h3_async_drain(struct cwist_h3_async_queue *q) {
    uint64_t junk;
    while (read(q->wake_rd, &junk, sizeof(junk)) > 0) {
    }
    /* Take the stack after the read: a push that misses this take sees an
     * empty stack and writes the fd again. Only this (engine) thread closes,
     * never concurrently with a drain. */
    if (atomic_load_explicit(&q->head, memory_order_relaxed) == H3_ASYNC_CLOSED) return;
    h3_async_node *stack = atomic_exchange_explicit(&q->head, NULL, memory_order_acquire);
    h3_async_node *list = NULL; /* oldest first */
    while (stack) {
        h3_async_node *next = stack->next;
        stack->next = list;
        list = stack;
        stack = next;
    }
    while (list) {
        h3_async_node *n = list;
        list = n->next;
        if (n->sse_kick) {
            struct cwist_h3_sse_handle *sh = n->sse_kick;
            atomic_store_explicit(&sh->kick_pending, 0, memory_order_release);
            h3_stream_ctx_t *sst = sh->st;
            if (sst && sst->stream && sst->write_state < 2)
                lsquic_stream_wantwrite(sst->stream, 1);
            h3_async_node_discard(n);
            continue;
        }
        if (n->dgram_conn) {
            /* Datagrams queued off this thread: arm lsquic, if the
             * connection is still alive. Only this thread frees it. */
            size_t b = h3_reg_bucket(n->dgram_conn);
            pthread_mutex_t *lk = h3_reg_lock_for(b);
            pthread_mutex_lock(lk);
            h3_conn_ctx_t *cc = h3_reg_find_locked(n->dgram_conn, b);
            pthread_mutex_unlock(lk);
            if (cc && pthread_equal(cc->owner, pthread_self())) h3_dgram_kick(cc);
            h3_async_node_discard(n);
            continue;
        }
        h3_stream_ctx_t *st = n->p ? n->p->st : NULL;
        if (!st || !st->stream) {
            h3_async_node_discard(n);
            continue;
        }
        st->req = n->req;
        st->res = n->send;
        if (n->send_owned && n->send != n->res) cwist_http_response_destroy(n->res);
        n->p->st = NULL;
        cwist_h3_pending_release(st->pending); /* the stream's own ref */
        st->pending = NULL;
        cwist_h3_pending_release(n->p);        /* the completion's ref */
        free(n);
        st->response_ready = 1;
        lsquic_stream_wantwrite(st->stream, 1);
    }
}

/* Every lsquic_conn_get_ctx(conn) callsite below reads this wrapper's
 * ->h3_ctx instead of casting the raw ctx pointer directly. */
/**
 * @brief Extract the shared server context from a connection's context wrapper.
 * @param conn Connection whose ctx was set up as h3_conn_ctx_t, or NULL.
 * @return The shared cwist_http3_context*, or NULL if @p conn or its ctx is
 *         NULL.  Not owned by the caller.
 */
static inline cwist_http3_context *h3_shared_ctx(lsquic_conn_t *conn) {
    h3_conn_ctx_t *cc = conn ? (h3_conn_ctx_t *)lsquic_conn_get_ctx(conn) : NULL;
    return cc ? cc->h3_ctx : NULL;
}

#ifdef CWIST_WEBTRANSPORT_SERVER

typedef enum cwist_wt_handle_kind {
    CWIST_WT_HANDLE_SESSION = 1,
    CWIST_WT_HANDLE_STREAM = 2,
} cwist_wt_handle_kind_t;

typedef struct cwist_wt_handle {
    uint64_t magic;
    uint16_t version;
    uint16_t kind;
    uint32_t flags;
    void *ptr;
    struct cwist_wt_handle *parent;
    struct cwist_wt_handle *first_child;
    struct cwist_wt_handle *next_sibling;
#ifdef CWIST_WT_STOCK_LSQUIC
    lsquic_conn_t *conn;                 /* session: owning connection */
    uint64_t session_id;                 /* session: CONNECT stream id */
    struct cwist_wt_handle *next_session; /* session: h3_conn_ctx_t list */
#endif
} cwist_wt_handle_t;

#define CWIST_WT_HANDLE_MAGIC UINT64_C(0x4357495354575431)
#define CWIST_WT_HANDLE_VERSION 1
#define CWIST_WT_HANDLE_FLAG_NOTIFIED (1u << 0)

/**
 * @brief Allocate a new typed WebTransport handle wrapping @p ptr.
 * @param kind Handle kind tag (session or stream).
 * @param ptr Underlying lsquic object to wrap; must not be NULL.
 * @return The new handle, or NULL if @p ptr is NULL or allocation fails.
 */
static cwist_wt_handle_t *cwist_wt_handle_new(cwist_wt_handle_kind_t kind, void *ptr) {
    if (!ptr) return NULL;
    cwist_wt_handle_t *handle = calloc(1, sizeof(*handle));
    if (!handle) return NULL;
    handle->magic = CWIST_WT_HANDLE_MAGIC;
    handle->version = CWIST_WT_HANDLE_VERSION;
    handle->kind = (uint16_t)kind;
    handle->ptr = ptr;
    return handle;
}

/**
 * @brief Free a handle and, recursively, all of its child handles.
 * Detaches the handle from its parent's child list first.  Safe to call
 * with NULL.
 * @param Handle to free; ownership is consumed.
 */
static void cwist_wt_handle_free(cwist_wt_handle_t *handle) {
    if (!handle) return;
    while (handle->first_child) {
        cwist_wt_handle_t *next = handle->first_child;
        handle->first_child = next->next_sibling;
        next->magic = 0;
        next->ptr = NULL;
        next->parent = NULL;
        next->first_child = NULL;
        next->next_sibling = NULL;
        free(next);
    }
    if (handle->parent) {
        cwist_wt_handle_t **link = &handle->parent->first_child;
        while (*link) {
            if (*link == handle) {
                *link = handle->next_sibling;
                break;
            }
            link = &(*link)->next_sibling;
        }
    }
    handle->magic = 0;
    handle->ptr = NULL;
    handle->parent = NULL;
    handle->first_child = NULL;
    handle->next_sibling = NULL;
    free(handle);
}

/**
 * @brief Validate an opaque pointer and cast it to a typed handle.
 * Checks the magic, version, kind tag, and wrapped pointer.
 * @param handle Opaque pointer supplied by the application.
 * @param kind Expected handle kind.
 * @return The typed handle, or NULL if any validation check fails.
 */
static cwist_wt_handle_t *cwist_wt_handle_cast(void *handle, cwist_wt_handle_kind_t kind) {
    cwist_wt_handle_t *h = (cwist_wt_handle_t *)handle;
    if (!h || h->magic != CWIST_WT_HANDLE_MAGIC || h->version != CWIST_WT_HANDLE_VERSION ||
        h->kind != (uint16_t)kind || !h->ptr) {
        return NULL;
    }
    return h;
}

/**
 * @brief Resolve an opaque handle to its underlying lsquic stream.
 * @return The wrapped lsquic_stream_t*, or NULL if @p handle is not a valid
 *         stream-kind handle.  Not owned by the caller.
 */
static lsquic_stream_t *cwist_wt_handle_stream(void *handle) {
    cwist_wt_handle_t *h = cwist_wt_handle_cast(handle, CWIST_WT_HANDLE_STREAM);
    return h ? (lsquic_stream_t *)h->ptr : NULL;
}

#ifdef CWIST_WT_SESSION_API
/**
 * @brief Resolve an opaque handle to its underlying WebTransport session.
 * @return The wrapped lsquic_wt_session_t*, or NULL if @p handle is not a
 *         valid session-kind handle.  Not owned by the caller.
 */
static lsquic_wt_session_t *cwist_wt_handle_session(void *handle) {
    cwist_wt_handle_t *h = cwist_wt_handle_cast(handle, CWIST_WT_HANDLE_SESSION);
    return h ? (lsquic_wt_session_t *)h->ptr : NULL;
}
#endif

#endif /* CWIST_WEBTRANSPORT_SERVER */

/* ------------------------------------------------------------------ */
/* Header-set interface for lsquic (QPACK decode)                     */
/* ------------------------------------------------------------------ */

/* Browsers routinely send more than 64 HTTP/3 headers once Client Hints,
 * security metadata and cookies are included.  Keep a firm per-stream cap,
 * but leave enough headroom that a late Cookie or :path is never discarded. */
#define H3_MAX_HEADERS 256
#define H3_DECODE_BUF_SIZE 131072
/* Largest request header section accepted, advertised to the peer as
 * SETTINGS_MAX_FIELD_SECTION_SIZE (RFC 9114 section 4.2.2). It also keeps
 * every lsxpack slot offset within LSXPACK_MAX_STRLEN: the decode buffer
 * only takes a new field while decode_off is at most this size. */
#define H3_MAX_FIELD_SECTION_SIZE 65535
/* Longest request header name accepted (h3_apply_hset scratch buffer). */
#define H3_MAX_HEADER_NAME_LEN 1024
#define H3_MAX_RESPONSE_HEADERS 256
#define H3_RESPONSE_HEADER_BUF_SIZE 32768

typedef struct cwist_h3_hset {
    lsquic_stream_t *stream;
    struct cwist_h3_hset *next;  /* intrusive list of live hsets per ctx */
    struct cwist_h3_hset **prev; /* link to the pointer that points at us */
    cwist_http3_context *owner;  /* tracking context, NULL if untracked */
    struct lsxpack_header headers[H3_MAX_HEADERS];
    size_t count;
    char decode_buf[H3_DECODE_BUF_SIZE];
    size_t decode_off;
    /* Set once the section outgrows the slots or the buffer. The rest of
     * the section is still decoded (into discard, over decode_buf) so the
     * QPACK state stays in sync, and the request is answered 431 instead
     * of failing the whole connection. */
    int overflow;
    struct lsxpack_header discard;
} cwist_h3_hset_t;

/**
 * @brief Push an hset onto its owner's intrusive list of live hsets.
 *
 * No-op if @p ctx or @p hset is NULL.  The engine loop is single-threaded
 * and all hsi callbacks fire from it (or from engine destroy after the loop
 * has exited), so the list needs no locking.
 */
static void cwist_h3_hset_track(cwist_http3_context *ctx, cwist_h3_hset_t *hset) {
    if (!ctx || !hset) return;
    hset->owner = ctx;
    hset->next = (cwist_h3_hset_t *)ctx->hsets;
    hset->prev = (cwist_h3_hset_t **)&ctx->hsets;
    if (hset->next) hset->next->prev = &hset->next;
    ctx->hsets = hset;
}

/**
 * @brief Remove an hset from its owner's tracking list.
 * No-op for NULL or untracked hsets.  Does not free @p hset itself.
 */
static void cwist_h3_hset_untrack(cwist_h3_hset_t *hset) {
    if (!hset || !hset->owner) return;
    *hset->prev = hset->next;
    if (hset->next) hset->next->prev = hset->prev;
    hset->next = NULL;
    hset->prev = NULL;
    hset->owner = NULL;
}

/**
 * @brief Free all hsets still tracked by @p ctx.
 *
 * lsquic never calls hsi_discard_header_set for streams that are still open
 * when the engine is destroyed, so anything still tracked leaks without
 * this.  Must run after lsquic_engine_destroy() so a discard issued during
 * destroy has already untracked its hset (no double-free).
 */
static void cwist_h3_hset_sweep(cwist_http3_context *ctx) {
    if (!ctx) return;
    while (ctx->hsets) {
        cwist_h3_hset_t *hset = (cwist_h3_hset_t *)ctx->hsets;
        cwist_h3_hset_untrack(hset);
        free(hset);
    }
}

/**
 * @brief hsi_create_header_set callback: allocate a header set for @p stream.
 * @param hsi_ctx Tracking context (cwist_http3_context); may be NULL.
 * @param is_push_promise Unused in this implementation.
 * @return New tracked cwist_h3_hset_t, or NULL on OOM.  Ownership passes to
 *         lsquic, which releases it via cwist_h3_hsi_discard().
 */
static void *cwist_h3_hsi_create(void *hsi_ctx, lsquic_stream_t *stream, int is_push_promise) {
    (void)is_push_promise;
    cwist_h3_hset_t *hset = calloc(1, sizeof(*hset));
    if (!hset) return NULL;
    hset->stream = stream;
    cwist_h3_hset_track((cwist_http3_context *)hsi_ctx, hset);
    return hset;
}

/**
 * @brief hsi_prepare_decode callback: reserve decode storage for a header.
 * @param hset_p Header set.
 * @param xhdr Previous header when lsquic retries with a larger value
 *             requirement, NULL for a fresh slot.
 * @param req_space Required value capacity in bytes.
 * @return The (possibly resized) header slot, or NULL if the request exceeds
 *         the slot count, per-string, or decode-buffer limits.
 *
 * When @p xhdr is non-NULL the previously decoded name must be preserved:
 * only the value capacity is grown.  Reinitializing the slot here loses
 * :path/Cookie.
 */
static struct lsxpack_header *cwist_h3_hsi_prepare(void *hset_p, struct lsxpack_header *xhdr,
                                                   size_t req_space) {
    cwist_h3_hset_t *hset = hset_p;
    if (!hset) return NULL;

    if (xhdr) {
        /* One field longer than lsxpack can describe cannot be decoded at
         * all; only this case still fails the connection. */
        if (req_space > LSXPACK_MAX_STRLEN || xhdr->name_offset < 0 ||
            (size_t)xhdr->name_offset >= sizeof(hset->decode_buf) ||
            (size_t)xhdr->name_len > sizeof(hset->decode_buf) - (size_t)xhdr->name_offset ||
            xhdr->val_offset < 0 || (size_t)xhdr->val_offset > sizeof(hset->decode_buf)) {
            fprintf(stderr,
                    "[HTTP/3] Rejecting oversized QPACK header resize (space=%zu, offset=%d)\n",
                    req_space, (int)xhdr->name_offset);
            return NULL;
        }
        size_t val_start = (size_t)xhdr->name_offset + (size_t)xhdr->name_len;
        if (xhdr->val_offset > 0 && (size_t)xhdr->val_offset > val_start) {
            val_start = (size_t)xhdr->val_offset;
        }
        if (req_space > sizeof(hset->decode_buf) - val_start) {
            /* Does not fit where it started: switch to overflow and move
             * what was decoded so far to the start of the buffer, which
             * always has room for LSXPACK_MAX_STRLEN bytes. */
            size_t off = (size_t)xhdr->name_offset;
            size_t have = (val_start - off) + (size_t)xhdr->val_len;
            if (have > sizeof(hset->decode_buf) - off) have = sizeof(hset->decode_buf) - off;
            if (req_space > sizeof(hset->decode_buf) - (val_start - off)) return NULL;
            memmove(hset->decode_buf, hset->decode_buf + off, have);
            if (xhdr->val_offset >= (lsxpack_offset_t)off) xhdr->val_offset -= (lsxpack_offset_t)off;
            xhdr->name_offset = 0;
            hset->overflow = 1;
        }
        xhdr->val_len = (lsxpack_strlen_t)req_space;
        return xhdr;
    }

    if (!hset->overflow &&
        (hset->count >= H3_MAX_HEADERS || hset->decode_off > H3_MAX_FIELD_SECTION_SIZE ||
         req_space > sizeof(hset->decode_buf) - hset->decode_off))
        hset->overflow = 1;
    if (hset->overflow) {
        lsxpack_header_prepare_decode(&hset->discard, hset->decode_buf, 0,
                                      sizeof(hset->decode_buf));
        return &hset->discard;
    }
    lsxpack_header_prepare_decode(&hset->headers[hset->count], hset->decode_buf, hset->decode_off,
                                  sizeof(hset->decode_buf) - hset->decode_off);
    return &hset->headers[hset->count];
}

/**
 * @brief hsi_process_header callback: account for a completed header.
 * @param hset_p Header set.
 * @param xhdr Completed header; the QPACK decoder exposes the exact storage
 *             it used.  NULL marks the end of a header block.
 * @retval 0 Header accepted and accounted in the decode buffer, or
 *         dropped because the section overflowed (the request is answered
 *         431; returning an error here would fail the whole connection).
 */
static int cwist_h3_hsi_process_header(void *hset_p, struct lsxpack_header *xhdr) {
    cwist_h3_hset_t *hset = hset_p;
    /* A NULL header marks the end of a header block. */
    if (!hset || !xhdr) return 0;
    if (hset->overflow) return 0;

    /* The QPACK decoder exposes the exact storage used by this completed
     * header. */
    size_t total = lsxpack_header_get_dec_size(xhdr);
    if (total > sizeof(hset->decode_buf) - hset->decode_off) {
        hset->overflow = 1;
        return 0;
    }
    hset->decode_off += total;
    hset->count++;
    return 0;
}

/**
 * @brief hsi_discard_header_set callback: untrack and free a header set.
 * @param hset_p Header set previously returned by cwist_h3_hsi_create().
 */
static void cwist_h3_hsi_discard(void *hset_p) {
    cwist_h3_hset_untrack((cwist_h3_hset_t *)hset_p);
    free(hset_p);
}

static const struct lsquic_hset_if cwist_h3_hset_if = {
    .hsi_create_header_set = cwist_h3_hsi_create,
    .hsi_prepare_decode = cwist_h3_hsi_prepare,
    .hsi_process_header = cwist_h3_hsi_process_header,
    .hsi_discard_header_set = cwist_h3_hsi_discard,
};

#ifdef CWIST_WT_SESSION_API
static const struct lsquic_webtransport_if cwist_h3_wt_if;
#endif

/* ------------------------------------------------------------------ */
/* SSL context callback                                               */
/* ------------------------------------------------------------------ */

/**
 * @brief ea_get_ssl_ctx callback: pick the server SSL_CTX for a connection.
 * @param peer_ctx The cwist_http3_context registered as stream_if ctx.
 * @return Its current SSL_CTX, or NULL if @p peer_ctx is NULL.
 *
 * lsquic calls SSL_new() on the returned pointer right after this returns,
 * still on the engine thread, and the connection owns that reference from
 * then on. To bridge the window between this return and SSL_new() against a
 * concurrent cwist_http3_reload_context() swap-and-free, the callback takes
 * an extra reference and stores it in ssl_ctx_handout; the next handout (or
 * context destroy) drops the previous one, so at most one extra reference is
 * ever pinned.
 */
static SSL_CTX *cwist_h3_get_ssl_ctx(void *peer_ctx, const struct sockaddr *local) {
    (void)local;
    cwist_http3_context *h3_ctx = (cwist_http3_context *)peer_ctx;
    if (!h3_ctx) return NULL;
    pthread_rwlock_wrlock(&h3_ctx->ssl_ctx_lock);
    SSL_CTX *ssl_ctx = h3_ctx->ssl_ctx;
    if (ssl_ctx) SSL_CTX_up_ref(ssl_ctx);
    SSL_CTX *prev = h3_ctx->ssl_ctx_handout;
    h3_ctx->ssl_ctx_handout = ssl_ctx;
    pthread_rwlock_unlock(&h3_ctx->ssl_ctx_lock);
    if (prev) SSL_CTX_free(prev);
    return ssl_ctx;
}

/* ------------------------------------------------------------------ */
/* Packet-out callback                                                */
/* ------------------------------------------------------------------ */

#if defined(__linux__)
/* For C libraries whose headers lack them; h3_setup_cmsg() needs both. */
#ifndef UDP_SEGMENT
#define UDP_SEGMENT 103
#endif
#ifndef SOL_UDP
#define SOL_UDP 17
#endif
#endif

/**
 * @brief Build the ancillary-data block for one outgoing UDP datagram.
 * @param msg Message header to populate (msg_control/msg_controllen).
 * @param cbuf Control buffer, zeroed here.
 * @param cbuf_sz Capacity of @p cbuf.
 * @param spec lsquic output spec carrying addresses and ECN bits.
 * @param gso_seg UDP_SEGMENT segment size, or 0 to omit the cmsg (Linux only).
 *
 * Adds, as platform support allows: UDP_SEGMENT (Linux GSO), IP_PKTINFO /
 * IP_SENDSRCADDR / IPV6_PKTINFO with a non-anyhole local source address, and
 * IP_TOS / IPV6_TCLASS for ECN.  msg_control is reset to NULL when nothing
 * was queued.
 */
static void h3_setup_cmsg(struct msghdr *msg, char *cbuf, size_t cbuf_sz,
                          const struct lsquic_out_spec *spec, uint16_t gso_seg) {
    msg->msg_control = cbuf;
    msg->msg_controllen = cbuf_sz;
    memset(cbuf, 0, cbuf_sz);
    size_t ctl_len = 0;

#if defined(__linux__)
    if (gso_seg > 0) {
        struct cmsghdr *cmsg = (struct cmsghdr *)(cbuf + ctl_len);
        cmsg->cmsg_level = SOL_UDP;
        cmsg->cmsg_type = UDP_SEGMENT;
        cmsg->cmsg_len = CMSG_LEN(sizeof(uint16_t));
        memcpy(CMSG_DATA(cmsg), &gso_seg, sizeof(uint16_t));
        ctl_len += CMSG_SPACE(sizeof(uint16_t));
    }
#else
    (void)gso_seg;
#endif

    if (spec->local_sa && spec->dest_sa) {
        if (spec->dest_sa->sa_family == AF_INET && spec->local_sa->sa_family == AF_INET) {
            struct in_addr addr = ((const struct sockaddr_in *)spec->local_sa)->sin_addr;
            if (addr.s_addr != INADDR_ANY) {
#if defined(__linux__) && defined(IP_PKTINFO)
                struct cmsghdr *cmsg = (struct cmsghdr *)(cbuf + ctl_len);
                cmsg->cmsg_level = IPPROTO_IP;
                cmsg->cmsg_type = IP_PKTINFO;
                cmsg->cmsg_len = CMSG_LEN(sizeof(struct in_pktinfo));
                struct in_pktinfo info = {0};
                info.ipi_spec_dst = addr;
                memcpy(CMSG_DATA(cmsg), &info, sizeof(info));
                ctl_len += CMSG_SPACE(sizeof(struct in_pktinfo));
#elif defined(IP_SENDSRCADDR)
                struct cmsghdr *cmsg = (struct cmsghdr *)(cbuf + ctl_len);
                cmsg->cmsg_level = IPPROTO_IP;
                cmsg->cmsg_type = IP_SENDSRCADDR;
                cmsg->cmsg_len = CMSG_LEN(sizeof(struct in_addr));
                memcpy(CMSG_DATA(cmsg), &addr, sizeof(addr));
                ctl_len += CMSG_SPACE(sizeof(struct in_addr));
#endif
            }
        } else if (spec->dest_sa->sa_family == AF_INET6 && spec->local_sa->sa_family == AF_INET6) {
            const struct in6_addr *addr6 =
                &((const struct sockaddr_in6 *)spec->local_sa)->sin6_addr;
            if (memcmp(addr6, &in6addr_any, sizeof(struct in6_addr)) != 0) {
#if defined(IPV6_PKTINFO)
                struct cmsghdr *cmsg = (struct cmsghdr *)(cbuf + ctl_len);
                cmsg->cmsg_level = IPPROTO_IPV6;
                cmsg->cmsg_type = IPV6_PKTINFO;
                cmsg->cmsg_len = CMSG_LEN(sizeof(struct in6_pktinfo));
                struct in6_pktinfo info6 = {0};
                info6.ipi6_addr = *addr6;
                memcpy(CMSG_DATA(cmsg), &info6, sizeof(info6));
                ctl_len += CMSG_SPACE(sizeof(struct in6_pktinfo));
#endif
            }
        }
    }

#if defined(CWIST_H3_HAVE_ECN_CMSG)
    if (spec->ecn && spec->dest_sa) {
        if (spec->dest_sa->sa_family == AF_INET) {
            struct cmsghdr *cmsg = (struct cmsghdr *)(cbuf + ctl_len);
            cmsg->cmsg_level = IPPROTO_IP;
            cmsg->cmsg_type = IP_TOS;
            int tos = spec->ecn;
            cmsg->cmsg_len = CMSG_LEN(sizeof(tos));
            memcpy(CMSG_DATA(cmsg), &tos, sizeof(tos));
            ctl_len += CMSG_SPACE(sizeof(tos));
        }
#if defined(IPV6_TCLASS)
        else if (spec->dest_sa->sa_family == AF_INET6) {
            struct cmsghdr *cmsg = (struct cmsghdr *)(cbuf + ctl_len);
            cmsg->cmsg_level = IPPROTO_IPV6;
            cmsg->cmsg_type = IPV6_TCLASS;
            int tos = spec->ecn;
            cmsg->cmsg_len = CMSG_LEN(sizeof(tos));
            memcpy(CMSG_DATA(cmsg), &tos, sizeof(tos));
            ctl_len += CMSG_SPACE(sizeof(tos));
        }
#endif
    }
#endif

    msg->msg_controllen = ctl_len;
    if (ctl_len == 0) {
        msg->msg_control = NULL;
    }
}

/**
 * @brief Send a single lsquic output spec as one non-blocking datagram.
 * @param udp_fd Non-blocking UDP socket.
 * @param spec Spec carrying destination, source address, ECN, and iovecs.
 * @return sendmsg() result: bytes written, or -1 with errno set
 *         (EAGAIN/EWOULDBLOCK when the socket buffer is full).
 */
static int h3_send_one(int udp_fd, const struct lsquic_out_spec *spec) {
    char ctrl[256];
    struct msghdr msg = {0};
    msg.msg_name = (void *)spec->dest_sa;
    msg.msg_namelen = (spec->dest_sa && spec->dest_sa->sa_family == AF_INET)
                          ? sizeof(struct sockaddr_in)
                          : sizeof(struct sockaddr_in6);
    msg.msg_iov = (struct iovec *)spec->iov;
    msg.msg_iovlen = spec->iovlen;
    h3_setup_cmsg(&msg, ctrl, sizeof(ctrl), spec, 0);
    return (int)sendmsg(udp_fd, &msg, MSG_DONTWAIT);
}

#if !defined(__linux__)
/* True when @p udp_fd is an AF_INET6 socket. */
static bool h3_socket_is_inet6(int udp_fd) {
    struct sockaddr_storage self;
    socklen_t len = sizeof(self);
    return getsockname(udp_fd, (struct sockaddr *)&self, &len) == 0 && self.ss_family == AF_INET6;
}

/**
 * @brief Send one spec to an IPv4 peer through a dual-stack AF_INET6 socket.
 *
 * cwist_h3_normalize_packet_addrs() hands lsquic plain AF_INET addresses.
 * Linux accepts an AF_INET destination on an AF_INET6 socket; macOS and the
 * BSDs refuse it, so the peer is named by its IPv4-mapped address here. No
 * ancillary data is attached: the kernel picks the source address.
 */
static int h3_send_one_mapped(int udp_fd, const struct lsquic_out_spec *spec) {
    const struct sockaddr_in *dest4 = (const struct sockaddr_in *)spec->dest_sa;
    struct sockaddr_in6 dest6;
    memset(&dest6, 0, sizeof(dest6));
    dest6.sin6_family = AF_INET6;
    dest6.sin6_port = dest4->sin_port;
    dest6.sin6_addr.s6_addr[10] = 0xff;
    dest6.sin6_addr.s6_addr[11] = 0xff;
    memcpy(&dest6.sin6_addr.s6_addr[12], &dest4->sin_addr, sizeof(dest4->sin_addr));
    struct msghdr msg = {0};
    msg.msg_name = &dest6;
    msg.msg_namelen = sizeof(dest6);
    msg.msg_iov = (struct iovec *)spec->iov;
    msg.msg_iovlen = spec->iovlen;
    return (int)sendmsg(udp_fd, &msg, MSG_DONTWAIT);
}
#endif

#if defined(__linux__)
/**
 * @brief Total payload length across all iovecs of a spec.
 */
static size_t h3_spec_len(const struct lsquic_out_spec *spec) {
    size_t n = 0;
    for (unsigned k = 0; k < spec->iovlen; k++) n += spec->iov[k].iov_len;
    return n;
}

/**
 * @brief Whether two output specs share destination and local addresses.
 *
 * Used to coalesce equal-size datagrams into one UDP_SEGMENT GSO send;
 * differing ECN marks also split a run (checked by the caller).
 */
static bool h3_same_dest(const struct lsquic_out_spec *a, const struct lsquic_out_spec *b) {
    if (!a->dest_sa || !b->dest_sa) return false;
    if (a->dest_sa->sa_family != b->dest_sa->sa_family) return false;
    if (a->local_sa != b->local_sa) {
        if (!a->local_sa || !b->local_sa) return false;
        if (a->local_sa->sa_family != b->local_sa->sa_family) return false;
        if (a->local_sa->sa_family == AF_INET) {
            const struct sockaddr_in *x = (const struct sockaddr_in *)a->local_sa;
            const struct sockaddr_in *y = (const struct sockaddr_in *)b->local_sa;
            if (x->sin_port != y->sin_port || x->sin_addr.s_addr != y->sin_addr.s_addr)
                return false;
        } else {
            const struct sockaddr_in6 *x = (const struct sockaddr_in6 *)a->local_sa;
            const struct sockaddr_in6 *y = (const struct sockaddr_in6 *)b->local_sa;
            if (x->sin6_port != y->sin6_port ||
                memcmp(&x->sin6_addr, &y->sin6_addr, sizeof(x->sin6_addr)) != 0)
                return false;
        }
    }
    if (a->dest_sa->sa_family == AF_INET) {
        const struct sockaddr_in *x = (const struct sockaddr_in *)a->dest_sa;
        const struct sockaddr_in *y = (const struct sockaddr_in *)b->dest_sa;
        return x->sin_port == y->sin_port && x->sin_addr.s_addr == y->sin_addr.s_addr;
    }
    const struct sockaddr_in6 *x = (const struct sockaddr_in6 *)a->dest_sa;
    const struct sockaddr_in6 *y = (const struct sockaddr_in6 *)b->dest_sa;
    return x->sin6_port == y->sin6_port &&
           memcmp(&x->sin6_addr, &y->sin6_addr, sizeof(x->sin6_addr)) == 0;
}
#endif

#if defined(__linux__)
/* Whether UDP GSO has been disabled at runtime.  Starts at -1 (unknown),
 * set to 1 if CWIST_H3_NO_GSO=1 env or if GSO sendmsg fails with a
 * hard error (ENOPROTOOPT, EIO, EMSGSIZE on a coalesced send).
 * 0 means GSO is confirmed working. */
static _Atomic int h3_gso_state = -1; /* -1 = unknown, 0 = enabled, 1 = disabled */

/**
 * @brief Fallback sender used when UDP GSO is disabled: batches specs into
 *        sendmmsg(2) calls of up to 64 messages.
 * @param udp_fd Non-blocking UDP socket.
 * @param specs Output spec array.
 * @param i Index of the first spec not yet sent.
 * @param n_specs Total number of specs.
 * @return Number of specs consumed (>= @p i), or -1 if the very first send
 *         failed with a hard error.  EAGAIN/EWOULDBLOCK stops the batch
 *         without being reported as an error; a failed batch start falls
 *         back to h3_send_one() for that single spec.
 */
static bool h3_udp_is_peer_error(int err) {
    return err == ECONNREFUSED || err == ENETUNREACH || err == EHOSTUNREACH || err == EMSGSIZE;
}

static int h3_sendmmsg_batch(int udp_fd, const struct lsquic_out_spec *specs, unsigned i,
                             unsigned n_specs) {
    struct mmsghdr msgs[64];
    char ctrl_bufs[64][256];

    while (i < n_specs) {
        unsigned batch = n_specs - i;
        if (batch > 64) batch = 64;

        for (unsigned k = 0; k < batch; k++) {
            const struct lsquic_out_spec *spec = &specs[i + k];
            struct msghdr *msg = &msgs[k].msg_hdr;
            memset(msg, 0, sizeof(*msg));
            msg->msg_name = (void *)spec->dest_sa;
            msg->msg_namelen = (spec->dest_sa && spec->dest_sa->sa_family == AF_INET)
                                   ? sizeof(struct sockaddr_in)
                                   : sizeof(struct sockaddr_in6);
            msg->msg_iov = (struct iovec *)spec->iov;
            msg->msg_iovlen = spec->iovlen;
            h3_setup_cmsg(msg, ctrl_bufs[k], sizeof(ctrl_bufs[k]), spec, 0);
            msgs[k].msg_len = 0;
        }

        int res = sendmmsg(udp_fd, msgs, batch, MSG_DONTWAIT);
        if (res > 0) {
            i += (unsigned)res;
            if ((unsigned)res < batch) break;
            continue;
        }
        if (res < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (h3_udp_is_peer_error(errno)) {
                i++;
                continue;
            }
            if (i > 0) return (int)i;
            int nw = h3_send_one(udp_fd, &specs[i]);
            if (nw >= 0) {
                i++;
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (h3_udp_is_peer_error(errno)) {
                i++;
                continue;
            }
            return -1;
        }
        break;
    }
    return (int)i;
}
#endif

/**
 * @brief ea_packets_out callback: emit lsquic's queued UDP packets.
 * @param ctx Points at the UDP socket fd (int).
 * @param specs Packets to send.
 * @param n_specs Number of entries in @p specs.
 * @return Number of specs consumed, or -1 if none could be sent and the
 *         first attempt hit a hard error.
 *
 * Linux: one-time GSO probe (CWIST_H3_NO_GSO=1 disables); runs of equal-size
 * datagrams to the same peer are coalesced into a single UDP_SEGMENT
 * sendmsg, with a permanent fallback to h3_sendmmsg_batch() if the kernel
 * rejects GSO.  EAGAIN/EWOULDBLOCK and transient ICMP-style errors
 * (ECONNREFUSED/ENETUNREACH/EHOSTUNREACH/EMSGSIZE) consume the run without
 * failing the callback or disabling GSO process-wide.  Non-Linux: plain
 * per-spec sendmsg loop.
 */
static int cwist_h3_packets_out(void *ctx, const struct lsquic_out_spec *specs, unsigned n_specs) {
    int udp_fd = *(int *)ctx;
#if defined(__linux__)
    /* One-time GSO probe: check env var on first call. */
    int gso_state = atomic_load_explicit(&h3_gso_state, memory_order_relaxed);
    if (__builtin_expect(gso_state < 0, 0)) {
        const char *no_gso = getenv("CWIST_H3_NO_GSO");
        gso_state = (no_gso && no_gso[0] == '1') ? 1 : 0;
        atomic_store_explicit(&h3_gso_state, gso_state, memory_order_relaxed);
    }

    if (!gso_state) {
        /* GSO fast path: coalesce runs of equal-size datagrams to the same
         * peer into one sendmsg with UDP_SEGMENT. */
        unsigned i = 0;
        while (i < n_specs) {
            size_t seg = h3_spec_len(&specs[i]);
            unsigned run = 1;
            unsigned niov = specs[i].iovlen;
            if (seg > 0 && seg <= 65535) {
                /* The joined payload must fit in one IPv4 UDP datagram: 65535
                 * minus 28 bytes of headers. A larger sendmsg fails with
                 * EMSGSIZE and would disable GSO. */
                unsigned max_segs = (unsigned)(65507 / seg);
                if (max_segs > 48) max_segs = 48;
                while (i + run < n_specs && run < max_segs && specs[i + run].ecn == specs[i].ecn &&
                       h3_same_dest(&specs[i], &specs[i + run]) &&
                       h3_spec_len(&specs[i + run]) == seg && niov + specs[i + run].iovlen <= 128) {
                    niov += specs[i + run].iovlen;
                    run++;
                }
            }
            if (run >= 2) {
                struct iovec iov[128];
                unsigned n = 0;
                for (unsigned k = 0; k < run; k++)
                    for (unsigned m = 0; m < specs[i + k].iovlen; m++)
                        iov[n++] = specs[i + k].iov[m];

                char ctrl[512];
                struct msghdr msg = {0};
                msg.msg_name = (void *)specs[i].dest_sa;
                msg.msg_namelen = (specs[i].dest_sa && specs[i].dest_sa->sa_family == AF_INET)
                                      ? sizeof(struct sockaddr_in)
                                      : sizeof(struct sockaddr_in6);
                msg.msg_iov = iov;
                msg.msg_iovlen = n;
                h3_setup_cmsg(&msg, ctrl, sizeof(ctrl), &specs[i], (uint16_t)seg);

                ssize_t nw = sendmsg(udp_fd, &msg, MSG_DONTWAIT);
                if (nw >= 0) {
                    i += run;
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                if (errno == ECONNREFUSED || errno == ENETUNREACH || errno == EHOSTUNREACH) {
                    /* Transient per-peer routing/ICMP error: skip this run
                     * without disabling UDP GSO for other peers. */
                    i += run;
                    continue;
                }
                if (errno == EMSGSIZE) {
                    /* Coalesced payload exceeded this path's MTU/GSO limit:
                     * send this run individually without disabling GSO globally. */
                    for (unsigned k = 0; k < run; k++) {
                        int s1 = h3_send_one(udp_fd, &specs[i]);
                        if (s1 < 0) {
                            if (errno == EAGAIN || errno == EWOULDBLOCK) return (int)i;
                            if (h3_udp_is_peer_error(errno)) {
                                i++;
                                continue;
                            }
                            return (i > 0) ? (int)i : -1;
                        }
                        i++;
                    }
                    continue;
                }
                /* GSO rejected by kernel/NIC: disable and fall back to sendmmsg. */
                atomic_store_explicit(&h3_gso_state, 1, memory_order_relaxed);
                return h3_sendmmsg_batch(udp_fd, specs, i, n_specs);
            }
            /* Single packet: send directly. */
            int nw = h3_send_one(udp_fd, &specs[i]);
            if (nw < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) return (int)i;
                if (h3_udp_is_peer_error(errno)) {
                    i++;
                    continue;
                }
                return (i > 0) ? (int)i : -1;
            }
            i++;
        }
        return (int)i;
    }

    /* sendmmsg fallback path (GSO disabled). */
    return h3_sendmmsg_batch(udp_fd, specs, 0, n_specs);
#else
    unsigned i = 0;
    bool inet6_socket = h3_socket_is_inet6(udp_fd);
    for (; i < n_specs; ++i) {
        bool mapped = inet6_socket && specs[i].dest_sa && specs[i].dest_sa->sa_family == AF_INET;
        int nw = mapped ? h3_send_one_mapped(udp_fd, &specs[i]) : h3_send_one(udp_fd, &specs[i]);
        if (nw < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return (int)i;
            if (errno == ECONNREFUSED || errno == ENETUNREACH || errno == EHOSTUNREACH ||
                errno == EMSGSIZE)
                continue;
            return (i > 0) ? (int)i : -1;
        }
    }
    return (int)i;
#endif
}

/* ------------------------------------------------------------------ */
/* ALPN selection callback (BoringSSL)                                */
/* ------------------------------------------------------------------ */

/**
 * @brief ALPN selection callback (BoringSSL): pick "h3" or "h3-29".
 * @param out/onout Receives a pointer into the client's protocol list.
 * @retval SSL_TLSEXT_ERR_OK A supported protocol was selected.
 * @retval SSL_TLSEXT_ERR_ALERT_FATAL No supported protocol offered; abort
 *         the handshake with no_application_protocol (RFC 9001 section 8.1).
 */
static int cwist_h3_alpn_select_cb(SSL *ssl, const uint8_t **out, uint8_t *outlen,
                                   const uint8_t *in, unsigned inlen, void *arg) {
    (void)ssl;
    (void)arg;
    static const char *const protos[] = {"h3", "h3-29"};
    for (size_t p = 0; p < sizeof(protos) / sizeof(protos[0]); ++p) {
        const char *proto = protos[p];
        size_t plen = strlen(proto);
        const uint8_t *ptr = in;
        const uint8_t *end = in + inlen;
        while (ptr < end) {
            uint8_t len = *ptr++;
            if (ptr + len > end) break;
            if (len == plen && memcmp(ptr, proto, plen) == 0) {
                *out = ptr;
                *outlen = (uint8_t)plen;
                return SSL_TLSEXT_ERR_OK;
            }
            ptr += len;
        }
    }
    return SSL_TLSEXT_ERR_ALERT_FATAL;
}

/* ------------------------------------------------------------------ */
/* Stream callbacks                                                   */
/* ------------------------------------------------------------------ */

/**
 * @brief lsquic logger sink: write one log buffer to stderr.
 * @return Number of bytes written.
 */
static int cwist_h3_log_stderr(void *ctx, const char *buf, size_t len) {
    (void)ctx;
    return (int)fwrite(buf, 1, len, stderr);
}

/**
 * @brief on_new_conn callback: allocate and install the per-connection ctx.
 * @param stream_if_ctx The shared cwist_http3_context.
 * @return New h3_conn_ctx_t (stored on the connection), or NULL on OOM.
 *
 * On OOM the connection proceeds with a NULL ctx: every consumer tolerates
 * that, but the connection gets no request dispatch or datagram support.
 * The wrapper carries the shared config plus this connection's own
 * mutex-guarded datagram queue.
 */
static lsquic_conn_ctx_t *cwist_h3_on_new_conn(void *stream_if_ctx, lsquic_conn_t *conn) {
    cwist_http3_context *h3_ctx = stream_if_ctx;
    h3_conn_ctx_t *cc = (h3_conn_ctx_t *)calloc(1, sizeof(*cc));
    if (!cc) {
        /* OOM at connection-accept time: proceed without a ctx rather than
         * risk type confusion by storing a bare cwist_http3_context* here
         * on some paths and a h3_conn_ctx_t* on others. Every consumer
         * below already tolerates lsquic_conn_get_ctx() returning NULL
         * (h3_shared_ctx(), the datagram callbacks); this connection just
         * won't get request dispatch or datagram support. */
        CWIST_LOG_ERROR("[HTTP/3] OOM allocating per-connection context");
        return NULL;
    }
    cc->h3_ctx = h3_ctx;
    bool early_done = false;
    int early_group = 0;
    bool early = h3_early_claim(conn, &early_done, &early_group);
    cc->tls_early = (early && !early_done) ? 1 : 0;
    cc->tls_done = early_done ? 1 : 0;
    if (early_done && early_group) cc->tls_group = early_group;
    pthread_mutex_init(&cc->dgram_lock, NULL);
    cc->conn = conn;
    cc->owner = pthread_self();
    lsquic_conn_set_ctx(conn, (lsquic_conn_ctx_t *)cc);
    h3_reg_add(cc);
    return (lsquic_conn_ctx_t *)cc;
}

/**
 * @brief on_conn_closed callback: log the close status and free the
 *        per-connection ctx, including any queued datagrams.
 *
 * Deliberately avoids lsquic_conn_get_info(): it lazily allocates the
 * bandwidth sampler even while the connection is being destroyed, leaking it
 * under LSAN.  Stats must be collected while the connection is alive.
 */
static void cwist_h3_on_conn_closed(lsquic_conn_t *conn) {
    if (!conn) return;
    h3_early_clear_fail(conn);
    char errbuf[256] = {0};
    enum LSQUIC_CONN_STATUS status = lsquic_conn_status(conn, errbuf, sizeof(errbuf));
    fprintf(stderr, "[HTTP/3] Conn close status=%d msg=%s\n", (int)status,
            errbuf[0] ? errbuf : "(none)");
    /* No lsquic_conn_get_info() here: it lazily allocates the bandwidth
     * sampler (lsquic_send_ctl_get_bw) even while the connection is being
     * destroyed, leaking it under LSAN.  Stats would have to be collected
     * while the connection is alive. */
    h3_conn_ctx_t *cc = (h3_conn_ctx_t *)lsquic_conn_get_ctx(conn);
    if (cc) {
        /* After this no sender can reach cc: one that found it before
         * held the stripe lock until it was done with it. */
        h3_reg_remove(cc);
        pthread_mutex_lock(&cc->dgram_lock);
        h3_dgram_node_t *n = cc->dgram_head;
        cc->dgram_head = cc->dgram_tail = NULL;
#ifdef CWIST_WT_SESSION_API
        /* Normally emptied when the channel stream closes; splice any
         * remainder onto the list freed below. */
        if (cc->dgc_head) {
            cc->dgc_tail->next = n;
            n = cc->dgc_head;
        }
        cc->dgc_head = cc->dgc_tail = NULL;
        cc->dgc_stream = NULL;
#endif
        pthread_mutex_unlock(&cc->dgram_lock);
        h3_dgram_free_list(n);
        pthread_mutex_destroy(&cc->dgram_lock);
        free(cc);
    }
}

/**
 * @brief on_conncloseframe_received callback: a CONNECTION_CLOSE frame
 *        arrived from the peer.
 *
 * Record it on the shared context so post-serve diagnostics can see why the
 * peer went away without scraping the CWIST_H3_DEBUG journal.  Runs on the
 * engine thread; the last_close_* fields are published to readers that call
 * cwist_http3_last_close_error() after the serve loop has stopped.
 */
static void cwist_h3_on_conncloseframe_received(lsquic_conn_t *conn, int app_error,
                                                uint64_t error_code, const char *reason,
                                                int reason_len) {
    cwist_http3_context *h3_ctx = h3_shared_ctx(conn);
    if (!h3_ctx) return;
    h3_ctx->last_close_app_error = app_error;
    h3_ctx->last_close_code = error_code;
    if (reason && reason_len > 0) {
        size_t n = (size_t)reason_len >= sizeof(h3_ctx->last_close_reason)
                       ? sizeof(h3_ctx->last_close_reason) - 1
                       : (size_t)reason_len;
        memcpy(h3_ctx->last_close_reason, reason, n);
        h3_ctx->last_close_reason[n] = '\0';
    } else {
        h3_ctx->last_close_reason[0] = '\0';
    }
    /* Publishes the fields above to cwist_http3_last_close_error(). */
    __atomic_store_n(&h3_ctx->last_close_received, 1, __ATOMIC_RELEASE);
}

/* The request whose handler is running on this thread, with the stream it
 * arrived on. req->private_data cannot be used for that: the app router
 * points it at its middleware executor while a route handler runs and
 * clears it afterwards, so inside an app handler it is not a stream, and
 * neither is it for a request that did not arrive over HTTP/3. */
static _Thread_local const cwist_http_request *t_h3_handler_req;
static _Thread_local lsquic_stream_t *t_h3_handler_stream;

/* Stream of @p req when it is the HTTP/3 request being handled on this
 * thread, else NULL. */
static lsquic_stream_t *h3_handler_stream(const cwist_http_request *req) {
    return (req && req == t_h3_handler_req) ? t_h3_handler_stream : NULL;
}

cwist_sstring *cwist_http3_request_client_ip(const cwist_http_request *req) {
    if (!req) return NULL;
    /* Only the HTTP/3 request currently being handled on this engine thread
     * has a live stream we may safely query. Falling back to req->private_data
     * risks type confusion with cwist_app's stack mw_executor_ctx on deferred
     * worker threads, cross-thread data races on lsquic_stream_t, or UAF
     * after stream close. */
    const lsquic_stream_t *stream = h3_handler_stream(req);
    if (!stream) return NULL;
    lsquic_conn_t *conn = lsquic_stream_conn(stream);
    if (!conn) return NULL;
    const struct sockaddr *local = NULL;
    const struct sockaddr *peer = NULL;
    if (lsquic_conn_get_sockaddr(conn, &local, &peer) != 0) return NULL;
    return cwist_http_client_ip_from_sockaddr(peer);
}

/**
 * @brief on_new_stream callback: allocate the per-request stream context.
 * @return New stream ctx with an empty cwist_http_request ("HTTP/3"), or
 *         NULL on OOM (the stream then fails to open).
 *
 * Server-pushed streams (only possible when push is enabled) are processed
 * the same way as client-initiated ones.  Per RFC 9218 Section 6 a server
 * MUST NOT send PRIORITY_UPDATE for a request stream, so the default
 * scheduling priority is kept and lsquic_stream_set_priority() is never
 * called here.
 */
static lsquic_stream_ctx_t *cwist_h3_on_new_stream(void *stream_if_ctx, lsquic_stream_t *stream) {
    cwist_http3_context *h3_ctx = (cwist_http3_context *)stream_if_ctx;
    h3_stream_ctx_t *st = calloc(1, sizeof(*st));
    if (!st) return NULL;
    st->stream = stream;
    st->conn_ctx = (h3_conn_ctx_t *)lsquic_conn_get_ctx(lsquic_stream_conn(stream));
    if (!st->conn_ctx || st->conn_ctx->tls_early) {
        st->early_seen = 1;
    }
    st->req = cwist_http_request_create();
    if (!st->req) {
        free(st);
        return NULL;
    }
    cwist_sstring_assign(st->req->version, "HTTP/3");
    st->req->private_data = stream;
#ifdef CWIST_WEBTRANSPORT_SERVER
    st->is_webtransport = 0;
#endif

    /* Handle server-pushed streams */
    if (h3_ctx && h3_ctx->push_enabled && lsquic_stream_is_pushed(stream)) {
        /* Pushed streams have their request headers already included
         * in the PUSH_PROMISE.  We process them the same way. */
        lsquic_stream_wantread(stream, 1);
        return (lsquic_stream_ctx_t *)st;
    }

    /* RFC 9218 Section 6: a server MUST NOT send a PRIORITY_UPDATE frame for
     * a request stream.  lsquic_stream_set_priority() emits exactly that
     * frame when ext priorities are negotiated, and strict clients (Firefox/
     * neqo) close the connection with H3_FRAME_UNEXPECTED.  Keep the default
     * scheduling priority instead of touching the stream. */
    lsquic_stream_wantread(stream, 1);

    return (lsquic_stream_ctx_t *)st;
}

/**
 * @brief Split a :path value into req->path and req->query (parsed map).
 *
 * Allocates the query map in @p req 's arena when a query string is present.
 * No query string: the whole value becomes the path.
 */
/* h3_apply_header() and h3_parse_path() results: the request is malformed
 * (a stream error, RFC 9114 Section 4.1.2), or the server failed to store
 * it (an allocation failure: 500). */
#define H3_APPLY_MALFORMED (-1)
#define H3_APPLY_INTERNAL (-2)

static int h3_parse_path(cwist_http_request *req, const char *path) {
    const char *q = strchr(path, '?');
    if (q) {
        cwist_error_t path_err = cwist_sstring_assign_len(req->path, (char *)path, (size_t)(q - path));
        if (!cwist_error_is_ok(&path_err)) {
            cwist_error_dispose(&path_err);
            return H3_APPLY_INTERNAL;
        }
        cwist_error_dispose(&path_err);
        cwist_error_t query_err = cwist_sstring_assign(req->query, (char *)(q + 1));
        if (!cwist_error_is_ok(&query_err)) {
            cwist_error_dispose(&query_err);
            return H3_APPLY_INTERNAL;
        }
        cwist_error_dispose(&query_err);
        if (req->query_params) {
            cwist_query_map_clear(req->query_params);
        } else {
            req->query_params = cwist_query_map_create_in_arena(req->arena);
        }
        if (!req->query_params) return H3_APPLY_INTERNAL;
        if (req->query->size > 0 &&
            cwist_query_map_parse_checked(req->query_params, req->query->data) != 0)
            return -1;
    } else {
        cwist_error_t path_err = cwist_sstring_assign(req->path, (char *)path);
        if (!cwist_error_is_ok(&path_err)) {
            cwist_error_dispose(&path_err);
            return H3_APPLY_INTERNAL;
        }
        cwist_error_dispose(&path_err);
    }
    return 0;
}

/**
 * @brief Lightweight XOR checksum over a byte buffer.
 * @return XOR of all bytes (0 for an empty buffer).
 */
static uint8_t h3_xor_bytes(const unsigned char *buf, size_t len) {
    uint8_t x = 0;
    for (size_t i = 0; i < len; i++) x ^= buf[i];
    return x;
}

/**
 * @brief Whether a byte is a valid RFC 9110 field-name character
 *        (tchar: alphanumerics and !#$%&'*+-.^_`|~).
 */
static int h3_header_name_char_is_valid(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '!' ||
           c == '#' || c == '$' || c == '%' || c == '&' || c == '\'' || c == '*' || c == '+' ||
           c == '-' || c == '.' || c == '^' || c == '_' || c == '`' || c == '|' || c == '~';
}

/**
 * @brief Normalize a response header name to lowercase HTTP/3 form.
 * @param name Source name.
 * @param out Output buffer of at least @p out_len bytes.
 * @param out_len Capacity of @p out (NUL included).
 * @retval 0 Name copied to @p out as lowercase NUL-terminated text.
 * @retval -1 NULL/empty input, insufficient capacity, pseudo-header prefix,
 *            or a character outside the RFC 9110 field-name grammar.
 */
int cwist_http3_normalize_response_header_name(const char *name, char *out, size_t out_len) {
    if (!name || !out || out_len == 0) return -1;

    size_t len = strlen(name);
    if (len == 0 || len >= out_len || name[0] == ':') return -1;

    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!h3_header_name_char_is_valid(c)) return -1;
        out[i] = (char)tolower(c);
    }
    out[len] = '\0';
    return 0;
}

/**
 * @brief Whether a response header value is safe to put on the wire.
 * @retval 1 Every byte satisfies the RFC 9110 section 5.5 field-value
 *           grammar (no CTLs other than HTAB, so no CR/LF/NUL, and no DEL).
 * @retval 0 @p value is NULL or contains a forbidden byte; clients would
 *           reject the response as malformed.
 */
int cwist_http3_response_header_value_is_safe(const char *value) {
    if (!value) return 0;
    for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
        /* RFC 9110 section 5.5 allows HTAB inside a field value; any other
         * CTL (CR/LF in particular) or DEL makes the response malformed. */
        if ((*p < 0x20 && *p != '\t') || *p == 0x7f) return 0;
    }
    return 1;
}

/**
 * @brief Answer with a JSON error: @p status, @p body_json as the body (when
 *        the response has one) and Content-Type: application/json.
 */
static void h3_json_error(cwist_http_response *res, int status, const char *body_json) {
    res->status_code = status;
    if (res->body) cwist_sstring_assign(res->body, body_json);
    cwist_http_header_add(&res->headers, "Content-Type", "application/json");
}

/* A request field name is a token (RFC 9110 section 5.1) in lowercase (RFC
 * 9114 section 4.2); a pseudo-header is ':' followed by one. Anything else
 * makes the request malformed (RFC 9114 section 4.1.2). */
static bool h3_field_name_is_valid(const char *name, size_t len) {
    if (len == 0) return false;
    for (size_t i = (name[0] == ':') ? 1 : 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if ((c >= 'A' && c <= 'Z') || !h3_header_name_char_is_valid(c)) return false;
    }
    return name[0] != ':' || len > 1;
}

static bool h3_field_value_is_valid(const char *value, size_t len) {
    if (len > 0 &&
        (value[0] == ' ' || value[0] == '\t' || value[len - 1] == ' ' || value[len - 1] == '\t'))
        return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)value[i];
        if ((c < 0x20 && c != '\t') || c == 0x7f) return false;
    }
    return true;
}

static bool h3_name_is(const char *name, size_t len, const char *lit) {
    size_t n = strlen(lit);
    return len == n && memcmp(name, lit, n) == 0;
}

/* RFC 9114 section 4.2: connection-specific fields make a message
 * malformed; te may only carry "trailers", a keyword and so
 * case-insensitive (RFC 9110 section 10.1.4, RFC 5234 section 2.3). */
static bool h3_field_is_connection_specific(const char *name, size_t name_len, const char *value,
                                            size_t value_len) {
    if (h3_name_is(name, name_len, "connection") || h3_name_is(name, name_len, "keep-alive") ||
        h3_name_is(name, name_len, "proxy-connection") ||
        h3_name_is(name, name_len, "transfer-encoding") || h3_name_is(name, name_len, "upgrade"))
        return true;
    return h3_name_is(name, name_len, "te") &&
           (value_len != 8 || strncasecmp(value, "trailers", 8) != 0);
}

static int h3_parse_content_length(const char *value, size_t len, size_t *out) {
    if (len == 0) return -1;
    size_t parsed = 0;
    for (size_t i = 0; i < len; i++) {
        if (value[i] < '0' || value[i] > '9' || parsed > (SIZE_MAX - 9) / 10) return -1;
        parsed = parsed * 10 + (size_t)(value[i] - '0');
    }
    *out = parsed;
    return 0;
}

static void h3_authority_split(const char *a, size_t len, size_t *host_len, const char **port,
                               size_t *port_len) {
    size_t start = 0;
    if (len > 0 && a[0] == '[') {
        const char *close = (const char *)memchr(a, ']', len);
        if (close) start = (size_t)(close - a + 1);
    }
    const char *colon = start < len ? (const char *)memchr(a + start, ':', len - start) : NULL;
    *host_len = colon ? (size_t)(colon - a) : len;
    *port = colon ? colon + 1 : NULL;
    *port_len = colon ? len - *host_len - 1 : 0;
}

static bool h3_port_is_default(const char *port, size_t len, uint16_t default_port) {
    if (len == 0) return true;
    if (default_port == 0) return false;
    char buf[8];
    int n = snprintf(buf, sizeof(buf), "%u", (unsigned)default_port);
    return n > 0 && (size_t)n == len && memcmp(buf, port, len) == 0;
}

/* Compare Host and :authority per RFC 3986 section 6.2 / RFC 9114 section 4.3.1:
 * host names case-insensitively and omitted port equal to default port 443 (#1867). */
static bool h3_authority_matches(const char *a, size_t a_len, const char *b, size_t b_len,
                                 uint16_t default_port) {
    size_t ah, bh, ap_len, bp_len;
    const char *ap, *bp;
    h3_authority_split(a, a_len, &ah, &ap, &ap_len);
    h3_authority_split(b, b_len, &bh, &bp, &bp_len);
    if (ah != bh || strncasecmp(a, b, ah) != 0) return false;
    if (ap_len == bp_len && (ap_len == 0 || memcmp(ap, bp, ap_len) == 0)) return true;
    return h3_port_is_default(ap, ap_len, default_port) &&
           h3_port_is_default(bp, bp_len, default_port);
}

static int h3_apply_header(h3_stream_ctx_t *st, const char *name, size_t name_len,
                           const char *value, size_t value_len) {
    if (!h3_field_name_is_valid(name, name_len) || !h3_field_value_is_valid(value, value_len))
        return -1;
    cwist_http_request *req = st->req;
    if (strcmp(name, ":method") == 0) {
        /* RFC 9110 section 9.1: method = token. An empty or non-token value
         * (for example "GET x") makes the request malformed (RFC 9114
         * section 4.1.2); it must not be routed under a method it only
         * starts with. A well-formed but unknown token stays
         * CWIST_HTTP_UNKNOWN, which the app router answers with 501. */
        if (value_len == 0) return -1;
        for (size_t i = 0; i < value_len; i++) {
            if (!h3_header_name_char_is_valid((unsigned char)value[i])) return -1;
        }
        req->method = cwist_http_string_to_method_len(value, value_len);
        return 0;
    }
    if (strcmp(name, ":path") == 0) {
        if (!cwist_http_origin_target_is_valid(value, value_len)) st->invalid_path = 1;
        return h3_parse_path(req, value);
    }
    if (strcmp(name, ":authority") == 0 || strcmp(name, "host") == 0) {
        if (!cwist_http_host_is_valid(value, value_len)) return -1;
        const char *existing = cwist_http_header_get(req->headers, "host");
        if (existing && !h3_authority_matches(existing, strlen(existing), value, value_len, 443))
            return -1;
        if (!existing) {
            cwist_error_t err = cwist_http_header_add(&req->headers, "host", value);
            if (!cwist_error_is_ok(&err)) {
                cwist_error_dispose(&err);
                return H3_APPLY_INTERNAL;
            }
            cwist_error_dispose(&err);
        }
        return 0;
    }
    if (strcmp(name, ":scheme") == 0) {
        /* RFC 9114 section 4.1.2: an invalid pseudo-header value makes the
         * request malformed; :scheme is a URI scheme, RFC 3986 section 3.1:
         * ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ). */
        if (value_len == 0 || !isalpha((unsigned char)value[0])) return -1;
        for (size_t i = 1; i < value_len; i++) {
            unsigned char c = (unsigned char)value[i];
            if (!isalnum(c) && c != '+' && c != '-' && c != '.') return -1;
        }
        return 0;
    }
    if (name[0] == ':') return 0;
    if (h3_field_is_connection_specific(name, name_len, value, value_len)) return -1;
    if (strcmp(name, "expect") == 0 &&
        (value_len != 12 || strncasecmp(value, "100-continue", 12) != 0)) {
        st->expectation_failed = 1;
        return 0;
    }
    if (strcmp(name, "content-length") == 0) {
        size_t content_length;
        if (h3_parse_content_length(value, value_len, &content_length) != 0 ||
            (st->has_content_length && req->content_length != content_length))
            return -1;
        st->has_content_length = true;
        req->content_length = content_length;
    }
    /* Cookie may arrive as one field per cookie-pair; the application gets
     * them joined (RFC 9114 section 4.2.1). */
    cwist_error_t err =
        strcmp(name, "cookie") == 0
            ? cwist_http_header_add_cookie_field(&req->headers, value)
            : cwist_http_header_add(&req->headers, strcmp(name, "referrer") == 0 ? "referer" : name,
                                    value);
    if (!cwist_error_is_ok(&err)) {
        cwist_error_dispose(&err);
        return H3_APPLY_INTERNAL;
    }
    cwist_error_dispose(&err);
    return 0;
}

/**
 * @brief Append one wire chunk to the sequenced-body buffer and feed every
 *        complete TASFA chunk to the ARQ assembler.
 * @retval 0 Chunk buffered and/or consumed; possibly no complete chunk yet.
 * @retval -1 Length overflow, assembler-capacity breach, OOM, or a chunk
 *            that fails to parse/feed; the caller resets the stream.
 * @retval -2 The buffers would exceed the connection's body budget
 *            (H3_CONN_BODY_BUDGET); the caller answers 503.
 *
 * HTTP/3 delivers an ordered QUIC byte stream, but an application-level
 * sequenced body can be split at arbitrary read boundaries.  Only one wire
 * chunk is buffered at a time; complete chunks are handed to the common
 * TASFA-style ARQ assembler.
 */
static int h3_seq_append_and_feed(h3_stream_ctx_t *st, const unsigned char *data, size_t len) {
    if (len == 0) return 0;
    if (len > SIZE_MAX - st->seq_len) return -1;
    size_t need = st->seq_len + len;
    if (need > st->seq_cap) {
        size_t cap = st->seq_cap ? st->seq_cap : 4096;
        while (cap < need) {
            if (cap > (CWIST_SEQ_HEADER_SIZE + UINT16_MAX) / 2) {
                cap = CWIST_SEQ_HEADER_SIZE + UINT16_MAX;
                break;
            }
            cap *= 2;
        }
        if (cap < need || cap > CWIST_SEQ_HEADER_SIZE + UINT16_MAX) return -1;
        if (!h3_body_charge(st, cap - st->seq_cap)) return -2;
        unsigned char *tmp = realloc(st->seq_buf, cap);
        if (!tmp) return -1;
        st->seq_buf = tmp;
        st->seq_cap = cap;
    }
    memcpy(st->seq_buf + st->seq_len, data, len);
    st->seq_len += len;

    while (st->seq_len >= CWIST_SEQ_HEADER_SIZE) {
        size_t payload_len = ((size_t)st->seq_buf[4] << 8) | st->seq_buf[5];
        size_t chunk_len = CWIST_SEQ_HEADER_SIZE + payload_len;
        if (payload_len == 0 || st->seq_len < chunk_len) break;
        cwist_seq_chunk_t chunk;
        if (!cwist_seq_chunk_parse(st->seq_buf, chunk_len, &chunk)) return -1;
        if (!st->body_assembler) {
            /* The first chunk makes the assembler reserve its whole buffer
             * (see cwist_seq_assembler_feed): charge that up front. */
            if (chunk.total == 0 || chunk.total > CWIST_SEQ_MAX_CHUNKS) return -1;
            size_t reserve = (size_t)chunk.total * chunk.chunk_size;
            if (reserve > CWIST_HTTP_MAX_BODY_SIZE) reserve = CWIST_HTTP_MAX_BODY_SIZE;
            reserve += (size_t)chunk.total * (sizeof(bool) + sizeof(uint16_t));
            if (!h3_body_charge(st, reserve)) return -2;
            st->body_assembler = cwist_seq_assembler_create_limited(CWIST_HTTP_MAX_BODY_SIZE);
            if (!st->body_assembler) return -1;
        }
        if (!cwist_seq_assembler_feed(st->body_assembler, &chunk)) return -1;
        memmove(st->seq_buf, st->seq_buf + chunk_len, st->seq_len - chunk_len);
        st->seq_len -= chunk_len;
    }
    return 0;
}

/* RFC 9114 Section 8.1 */
#define H3_INTERNAL_ERROR 0x102
#define H3_REQUEST_INCOMPLETE 0x10d
#define H3_MESSAGE_ERROR 0x10e
/* RFC 9297 Section 5.2 */
#define H3_DATAGRAM_ERROR 0x33

/**
 * @brief Reject a malformed request (RFC 9114 Sections 4.1.2, 4.2, 4.3).
 *
 * A malformed request is a stream error of type H3_MESSAGE_ERROR: the stream
 * is reset in both directions with that code and the request never reaches
 * the handler. on_close releases the stream context.
 */
static void h3_reject_malformed_request(lsquic_stream_t *stream, h3_stream_ctx_t *st) {
    st->malformed = 1;
    st->headers_done = 1;
    lsquic_stream_reset(stream, H3_MESSAGE_ERROR);
}

/**
 * @brief Abort a request stream that ended before a complete request
 *        arrived (no header section before FIN): RFC 9114 section 4.1 has
 *        the server abort its response with H3_REQUEST_INCOMPLETE.
 */
static void h3_reject_incomplete_request(lsquic_stream_t *stream, h3_stream_ctx_t *st) {
    st->malformed = 1;
    st->headers_done = 1;
    lsquic_stream_reset(stream, H3_REQUEST_INCOMPLETE);
}

/**
 * @brief Answer 501 to a CONNECT or extended CONNECT (RFC 9220) that no
 *        handler takes over.
 *
 * CWIST is not a proxy (RFC 9114 section 4.4) and has no handler for the
 * :protocol in question, so the request is refused on its header section
 * instead of waiting for the end of the stream, which a tunnel or a
 * WebSocket client never sends. The request never reaches the handler.
 */
static void h3_reject_connect(lsquic_stream_t *stream, h3_stream_ctx_t *st) {
    h3_body_release(st);
    st->malformed = 1;
    if (!st->res) st->res = cwist_http_response_create();
    if (!st->res) {
        lsquic_stream_close(stream);
        return;
    }
    h3_json_error(st->res, CWIST_HTTP_NOT_IMPLEMENTED, "{\"error\":\"CONNECT not supported\"}");
    st->response_ready = 1;
    lsquic_stream_wantread(stream, 0);
    lsquic_stream_shutdown(stream, 0);
    lsquic_stream_wantwrite(stream, 1);
}

/**
 * @brief Answer 413 for a request body over CWIST_HTTP_MAX_BODY_SIZE (RFC
 *        9110 section 15.5.14) and stop reading it; the request never
 *        reaches the handler.
 */
static void h3_reject_too_large(lsquic_stream_t *stream, h3_stream_ctx_t *st) {
    h3_body_release(st);
    if (!st->res) st->res = cwist_http_response_create();
    if (!st->res) {
        lsquic_stream_close(stream);
        return;
    }
    h3_json_error(st->res, 413 /* Payload Too Large */, "{\"error\":\"payload too large\"}");
    st->malformed = 1;
    st->response_ready = 1;
    lsquic_stream_wantread(stream, 0);
    lsquic_stream_shutdown(stream, 0);
    lsquic_stream_wantwrite(stream, 1);
}

/**
 * @brief Answer 503 when the connection already buffers H3_CONN_BODY_BUDGET
 *        bytes of request data, and stop reading this request.
 */
static void h3_reject_body_budget(lsquic_stream_t *stream, h3_stream_ctx_t *st) {
    CWIST_LOG_WARN("[HTTP/3] request body budget of %zu bytes exceeded on a "
                   "connection; answering 503",
                   H3_CONN_BODY_BUDGET);
    h3_body_release(st);
    if (!st->res) st->res = cwist_http_response_create();
    if (!st->res) {
        lsquic_stream_close(stream);
        return;
    }
    h3_json_error(st->res, CWIST_HTTP_SERVICE_UNAVAILABLE,
                  "{\"error\":\"too much buffered request data\"}");
    st->malformed = 1;
    st->response_ready = 1;
    lsquic_stream_wantread(stream, 0);
    lsquic_stream_shutdown(stream, 0);
    lsquic_stream_wantwrite(stream, 1);
}

/**
 * @brief Answer 500 when the server could not store a request (allocation
 * failure); the request never reaches the handler.
 */
static void h3_reject_internal_error(lsquic_stream_t *stream, h3_stream_ctx_t *st) {
    st->malformed = 1;
    st->headers_done = 1;
    if (!st->res) st->res = cwist_http_response_create();
    if (st->res)
        h3_json_error(st->res, CWIST_HTTP_INTERNAL_ERROR, "{\"error\":\"internal error\"}");
    st->response_ready = 1;
    lsquic_stream_wantread(stream, 0);
    lsquic_stream_shutdown(stream, 0);
    lsquic_stream_wantwrite(stream, 1);
}

static void h3_reject_expectation(lsquic_stream_t *stream, h3_stream_ctx_t *st) {
    st->malformed = 1;
    st->headers_done = 1;
    if (!st->res) st->res = cwist_http_response_create();
    if (st->res)
        h3_json_error(st->res, CWIST_HTTP_EXPECTATION_FAILED,
                      "{\"error\":\"expectation failed\"}");
    st->response_ready = 1;
    lsquic_stream_wantread(stream, 0);
    lsquic_stream_shutdown(stream, 0);
    lsquic_stream_wantwrite(stream, 1);
}

/**
 * @brief Answer 431 (RFC 6585 section 5) when the request header section is
 * larger than the server accepts; the request never reaches the handler and
 * the other streams on the connection are unaffected.
 */
static void h3_reject_header_too_large(lsquic_stream_t *stream, h3_stream_ctx_t *st) {
    st->malformed = 1;
    st->headers_done = 1;
    if (!st->res) st->res = cwist_http_response_create();
    if (st->res)
        h3_json_error(st->res, 431 /* Request Header Fields Too Large */,
                      "{\"error\":\"request header fields too large\"}");
    st->response_ready = 1;
    lsquic_stream_wantread(stream, 0);
    lsquic_stream_shutdown(stream, 0);
    lsquic_stream_wantwrite(stream, 1);
}

/**
 * @brief Decode the request header set and enforce RFC 9114 Section 4.3.1.
 * @retval true Header block complete and valid; st->req is populated and
 *         st->headers_done is set.  Also returns true (idempotently) when
 *         headers were already processed.
 * @retval false Headers not yet available, or the block is malformed and a
 *         stream has been reset with H3_MESSAGE_ERROR (st->malformed).
 *
 * Checks pseudo-header ordering/uniqueness, the CONNECT vs extended-CONNECT
 * completeness rules, mandatory :method/:scheme/:path for normal requests,
 * and the OPTIONS-only asterisk-form exception for an empty :path.
 */
static bool h3_apply_hset(lsquic_stream_t *stream, h3_stream_ctx_t *st, cwist_h3_hset_t *hs) {
    /* lsxpack exposes counted slices, not C strings, so each header needs a
     * NUL-terminated scratch copy to hand to strcmp()/h3_apply_header().
     * These used to be a malloc(name_len+1)/malloc(value_len+1) pair freed
     * at the bottom of every loop iteration - up to two heap round trips
     * per header, tens of them on a real request. The bounds below
     * (name_len <= 1024, value_len <= H3_DECODE_BUF_SIZE - 1) are already
     * enforced before anything touches these buffers, so a single
     * reusable pair sized to those same bounds, declared once outside the
     * loop, replaces all of that: h3_apply_header() copies out of them
     * before the next iteration overwrites them (see below), so reuse is
     * safe. */
    if (hs->overflow) {
        h3_reject_header_too_large(stream, st);
        return false;
    }
    char name_scratch[H3_MAX_HEADER_NAME_LEN + 1];
    char value_scratch[H3_DECODE_BUF_SIZE];
    bool seen_host = false;
    for (size_t i = 0; i < hs->count; ++i) {
        const struct lsxpack_header *xhdr = &hs->headers[i];
        const char *raw_name = lsxpack_header_get_name(xhdr);
        const char *raw_value = lsxpack_header_get_value(xhdr);
        size_t name_len = xhdr->name_len;
        size_t value_len = xhdr->val_len;
        if (name_len > H3_MAX_HEADER_NAME_LEN) {
            h3_reject_header_too_large(stream, st);
            return false;
        }
        if (!raw_name || !raw_value || name_len == 0 || value_len > H3_DECODE_BUF_SIZE - 1) {
            h3_reject_malformed_request(stream, st);
            return false;
        }
        char *name = name_scratch;
        char *value = value_scratch;
        memcpy(name, raw_name, name_len);
        name[name_len] = '\0';
        memcpy(value, raw_value, value_len);
        value[value_len] = '\0';
        if (name[0] == ':') {
            unsigned bit = 0;
            if (strcmp(name, ":method") == 0)
                bit = H3_PSEUDO_METHOD;
            else if (strcmp(name, ":scheme") == 0)
                bit = H3_PSEUDO_SCHEME;
            else if (strcmp(name, ":path") == 0)
                bit = H3_PSEUDO_PATH;
            else if (strcmp(name, ":authority") == 0)
                bit = H3_PSEUDO_AUTHORITY;
            else if (strcmp(name, ":protocol") == 0)
                bit = H3_PSEUDO_PROTOCOL;
            if (bit == 0 || st->seen_regular_header || (st->pseudo_seen & bit)) {
                h3_reject_malformed_request(stream, st);
                return false;
            }
            st->pseudo_seen |= bit;
            if (bit == H3_PSEUDO_METHOD && strcmp(value, "CONNECT") == 0) st->is_connect = 1;
            if (bit == H3_PSEUDO_PATH && value_len == 0) st->saw_empty_path = 1;
        } else {
            st->seen_regular_header = 1;
            if (strcmp(name, "host") == 0) {
                if (seen_host) {
                    h3_reject_malformed_request(stream, st);
                    return false;
                }
                seen_host = true;
            }
        }
        int applied = h3_apply_header(st, name, name_len, value, value_len);
        if (applied == H3_APPLY_INTERNAL) {
            h3_reject_internal_error(stream, st);
            return false;
        }
        if (applied != 0) {
            h3_reject_malformed_request(stream, st);
            return false;
        }
#ifdef CWIST_WEBTRANSPORT_SERVER
        if (strcmp(name, ":protocol") == 0 && strcmp(value, "webtransport") == 0)
            st->is_webtransport = 1;
#endif
#ifdef CWIST_WT_SESSION_API
        if (strcmp(name, ":protocol") == 0 && strcmp(value, CWIST_HTTP3_DATAGRAM_PROTOCOL) == 0)
            st->is_dgram_channel = 1;
#endif
    }
    /* RFC 9114 Section 4.3.1 completeness rules, evaluated once the whole
     * header block has been seen. */
    if (st->is_connect && !(st->pseudo_seen & H3_PSEUDO_PROTOCOL)) {
        /* Plain CONNECT: :scheme and :path MUST be omitted, :authority is
         * required. */
        if ((st->pseudo_seen & (H3_PSEUDO_SCHEME | H3_PSEUDO_PATH)) ||
            !(st->pseudo_seen & H3_PSEUDO_AUTHORITY)) {
            h3_reject_malformed_request(stream, st);
            return false;
        }
    } else if (st->is_connect) {
        /* Extended CONNECT (RFC 9220, e.g. WebTransport): :scheme, :path and
         * :authority are all required. */
        if (!(st->pseudo_seen & H3_PSEUDO_SCHEME) || !(st->pseudo_seen & H3_PSEUDO_PATH) ||
            !(st->pseudo_seen & H3_PSEUDO_AUTHORITY)) {
            h3_reject_malformed_request(stream, st);
            return false;
        }
    } else {
        /* Normal request: :method, :scheme and :path are mandatory,
         * :authority (or an equivalent Host header) is required for https,
         * and :protocol is only legal on extended CONNECT. */
        if (!(st->pseudo_seen & H3_PSEUDO_METHOD) || !(st->pseudo_seen & H3_PSEUDO_SCHEME) ||
            !(st->pseudo_seen & H3_PSEUDO_PATH) || (st->pseudo_seen & H3_PSEUDO_PROTOCOL) ||
            (!(st->pseudo_seen & H3_PSEUDO_AUTHORITY) &&
             !cwist_http_header_get(st->req->headers, "host"))) {
            h3_reject_malformed_request(stream, st);
            return false;
        }
        /* An empty :path is only legal for OPTIONS (asterisk-form). */
        if (st->saw_empty_path && (!st->req || st->req->method != CWIST_HTTP_OPTIONS)) {
            h3_reject_malformed_request(stream, st);
            return false;
        }
    }
    bool bad_asterisk = st->req && st->req->path && st->req->path->size == 1 &&
                        st->req->path->data[0] == '*' && st->req->method != CWIST_HTTP_OPTIONS;
    if (st->invalid_path || bad_asterisk) {
        h3_reject_malformed_request(stream, st);
        return false;
    }
    if (st->expectation_failed) {
        h3_reject_expectation(stream, st);
        return false;
    }
#ifdef CWIST_WEBTRANSPORT_SERVER
    if (!st->is_connect) st->is_webtransport = 0;
#endif
#ifdef CWIST_WT_SESSION_API
    if (!st->is_connect) st->is_dgram_channel = 0;
#endif
    st->headers_done = 1;
    char *seq_header = cwist_http_header_get(st->req->headers, "x-cwist-sequenced-data");
    st->sequenced_data =
        seq_header && (strcmp(seq_header, "1") == 0 || strcasecmp(seq_header, "true") == 0);
    return true;
}

/**
 * @brief Take the request header set from lsquic, apply it with
 *        h3_apply_hset() and free it.
 * @return h3_apply_hset()'s result; false (no change) while the header
 *         block has not arrived yet.
 */
static bool h3_process_stream_headers(lsquic_stream_t *stream, h3_stream_ctx_t *st) {
    if (st->headers_done) return true;
    /* lsquic_stream_get_hset() hands the set over: lsquic clears its own
     * pointer and never calls hsi_discard_header_set for it. Everything the
     * request needs is copied into st->req below, so free the set here on
     * every path; otherwise each request pins about 140 KB until the
     * context is destroyed. */
    void *hset = lsquic_stream_get_hset(stream);
    if (!hset) return false;
    bool ok = h3_apply_hset(stream, st, (cwist_h3_hset_t *)hset);
    cwist_h3_hsi_discard(hset);
    return ok;
}

static bool h3_trailer_is_prohibited(const char *name) {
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

/**
 * @brief Validate a trailer section (RFC 9114 section 4.1) and store allowed
 *        fields on st->req->trailers.
 * @retval true The section is well formed; allowed trailer fields were added
 *         to st->req->trailers and the request goes on.
 * @retval false The section is malformed (a pseudo-header, an invalid or a
 *         connection-specific field: RFC 9114 sections 4.1.2, 4.2 and 4.3)
 *         and the stream was reset with H3_MESSAGE_ERROR, or it is too
 *         large and the request is answered 431, or allocation failed (500).
 */
static bool h3_apply_trailers(lsquic_stream_t *stream, h3_stream_ctx_t *st,
                              const cwist_h3_hset_t *hs) {
    if (hs->overflow) {
        h3_body_release(st);
        h3_reject_header_too_large(stream, st);
        return false;
    }
    char name_scratch[H3_MAX_HEADER_NAME_LEN + 1];
    char value_scratch[H3_DECODE_BUF_SIZE];
    for (size_t i = 0; i < hs->count; ++i) {
        const struct lsxpack_header *xhdr = &hs->headers[i];
        const char *name = lsxpack_header_get_name(xhdr);
        const char *value = lsxpack_header_get_value(xhdr);
        size_t name_len = xhdr->name_len;
        size_t value_len = xhdr->val_len;
        if (name_len > H3_MAX_HEADER_NAME_LEN) {
            h3_body_release(st);
            h3_reject_header_too_large(stream, st);
            return false;
        }
        if (!name || !value || name_len == 0 || value_len > H3_DECODE_BUF_SIZE - 1 ||
            name[0] == ':' || !h3_field_name_is_valid(name, name_len) ||
            !h3_field_value_is_valid(value, value_len) ||
            h3_field_is_connection_specific(name, name_len, value, value_len)) {
            h3_body_release(st);
            h3_reject_malformed_request(stream, st);
            return false;
        }
        memcpy(name_scratch, name, name_len);
        name_scratch[name_len] = '\0';
        memcpy(value_scratch, value, value_len);
        value_scratch[value_len] = '\0';
        /* RFC 9110 section 6.5.1: prohibited trailer fields are dropped
         * rather than resetting the stream (matching HTTP/2). */
        if (h3_trailer_is_prohibited(name_scratch)) continue;
        if (st->req) {
            cwist_error_t terr =
                cwist_http_header_add(&st->req->trailers, name_scratch, value_scratch);
            if (!cwist_error_is_ok(&terr)) {
                cwist_error_dispose(&terr);
                h3_body_release(st);
                h3_reject_internal_error(stream, st);
                return false;
            }
        }
    }
    return true;
}

/* h3_read_body() result: a trailer section was refused, the stream is
 * already reset or answered. */
#define H3_READ_REFUSED (-2)

/**
 * @brief lsquic_stream_read() for a request stream whose header section is
 *        in, taking any trailer section on the way.
 *
 * lsquic queues a second HEADERS frame (trailers) as another header set and
 * fails every read until the application takes it with
 * lsquic_stream_get_hset(); that failure leaves errno as it was. The
 * trailers are validated and stored on st->req->trailers here and the read
 * is retried, so the request reaches its end of stream.
 * @return lsquic_stream_read()'s result, or H3_READ_REFUSED.
 */
static ssize_t h3_read_body(lsquic_stream_t *stream, h3_stream_ctx_t *st, unsigned char *buf,
                            size_t len) {
    for (;;) {
        errno = 0;
        ssize_t n = lsquic_stream_read(stream, buf, len);
        if (n >= 0 || !st->headers_done || errno == EAGAIN || errno == EWOULDBLOCK ||
            errno == ECONNRESET)
            return n;
        int saved = errno;
        void *hset = lsquic_stream_get_hset(stream);
        if (!hset) {
            errno = saved;
            return n;
        }
        bool ok = h3_apply_trailers(stream, st, (const cwist_h3_hset_t *)hset);
        cwist_h3_hsi_discard(hset);
        if (!ok) return H3_READ_REFUSED;
    }
}

/* Early-data requests one connection may have served before its handshake
 * completes; later early requests get 425. A replayed 0-RTT flight can carry
 * no more than this many requests to the application. */
#define H3_EARLY_MAX_REQUESTS 4

/**
 * @brief Whether a request that arrived as 0-RTT early data may be served
 *        now (and count it), or must be answered 425.
 *
 * Only safe methods without a body: GET, HEAD and OPTIONS (RFC 9110 section
 * 9.2.1). PUT and DELETE are idempotent but not safe, and a replay of an
 * earlier idempotent request can still undo a later one (RFC 8446 Appendix
 * E.5); RFC 8470 section 4 has clients send no unsafe methods in early data
 * anyway. At most H3_EARLY_MAX_REQUESTS per connection.
 */
static bool h3_stream_is_early_data(const cwist_http3_context *h3_ctx, const h3_conn_ctx_t *ecc,
                                    const h3_stream_ctx_t *st) {
    if (!h3_ctx || !st) return false;
    return __atomic_load_n(&h3_ctx->early_data_guard, __ATOMIC_ACQUIRE) &&
           (st->early_seen || !ecc || ecc->tls_early);
}

#ifdef CWIST_WEBTRANSPORT_SERVER
static size_t h3_wt_header_count(const cwist_http_header_node *head, const char *key) {
    size_t n = 0;
    for (const cwist_http_header_node *curr = head; curr; curr = curr->next) {
        if (curr->key && curr->key->data && strcasecmp(curr->key->data, key) == 0) n++;
    }
    return n;
}

/* Default same-origin check for WebTransport extended CONNECT (over HTTPS).
 * Rejects duplicate Origin/Host headers and any Origin whose scheme is not
 * https or whose authority does not match Host (default port 443 omitted).
 * Requests with no Origin header are allowed so non-browser clients (and
 * existing WebTransport tests that omit Origin) continue to connect;
 * browsers always send Origin on WebTransport handshakes. */
static bool h3_wt_origin_allowed(cwist_http_header_node *headers) {
    size_t origin_count = h3_wt_header_count(headers, "origin");
    if (h3_wt_header_count(headers, "host") > 1 || origin_count > 1) return false;
    if (origin_count == 0) return true;
    const char *origin = cwist_http_header_get(headers, "origin");
    const char *host = cwist_http_header_get(headers, "host");
    if (!origin || !host) return false;
    if (strncasecmp(origin, "https://", 8) != 0) return false;
    const char *auth = origin + 8;
    size_t alen = strlen(auth);
    if (alen == 0 || memchr(auth, '/', alen) || memchr(auth, '@', alen) ||
        memchr(auth, '?', alen) || memchr(auth, '#', alen))
        return false;
    size_t hlen = strlen(host);
    while (hlen > 0 && (host[hlen - 1] == ' ' || host[hlen - 1] == '\t')) hlen--;
    while (hlen > 0 && (*host == ' ' || *host == '\t')) {
        host++;
        hlen--;
    }
    if (hlen == 0) return false;
    return h3_authority_matches(auth, alen, host, hlen, 443);
}
#endif

#if defined(CWIST_WT_SESSION_API) || defined(CWIST_WT_STOCK_LSQUIC)
static void h3_reject_too_early(lsquic_stream_t *stream, h3_stream_ctx_t *st) {
    h3_body_release(st);
    st->malformed = 1;
    if (!st->res) st->res = cwist_http_response_create();
    if (!st->res) {
        lsquic_stream_close(stream);
        return;
    }
    h3_json_error(st->res, 425 /* Too Early */,
                  "{\"error\":\"too early, retry after handshake\"}");
    st->response_ready = 1;
    lsquic_stream_wantread(stream, 0);
    lsquic_stream_shutdown(stream, 0);
    lsquic_stream_wantwrite(stream, 1);
}
#endif

static bool h3_early_request_allowed(h3_conn_ctx_t *cc, const cwist_http_request *req,
                                     size_t body_len) {
    if (!cc || !req || body_len != 0) return false;
    if (req->method != CWIST_HTTP_GET && req->method != CWIST_HTTP_HEAD &&
        req->method != CWIST_HTTP_OPTIONS)
        return false;
    if (cc->early_requests >= H3_EARLY_MAX_REQUESTS) return false;
    cc->early_requests++;
    return true;
}

/**
 * @brief Whether a method is idempotent (RFC 9110 section 9.2.2); backs the
 *        public cwist_http3_method_is_idempotent().
 */
static bool h3_method_is_idempotent(cwist_http_method_t method) {
    switch (method) {
        case CWIST_HTTP_GET:
        case CWIST_HTTP_HEAD:
        case CWIST_HTTP_PUT:
        case CWIST_HTTP_DELETE:
        case CWIST_HTTP_OPTIONS: return true;
        default: return false;
    }
}

#ifdef CWIST_WT_STOCK_LSQUIC
/* ------------------------------------------------------------------ */
/* WebTransport on stock lsquic                                       */
/* ------------------------------------------------------------------ */

/* Stock lsquic (LSQUIC_WEBTRANSPORT_SERVER_SUPPORT) advertises the draft-02
 * SETTINGS and turns a peer bidi stream that opens with the 0x41 signal into
 * a raw byte stream tagged with its session id; the rest lives here. The
 * session is the extended-CONNECT stream, kept open after a 2xx response.
 * Datagrams carry the session's quarter stream id (RFC 9297 Section 2.1).
 * Closing writes a CLOSE_WEBTRANSPORT_SESSION capsule and FIN on the CONNECT
 * stream. Everything runs on the engine thread, so the per-connection
 * session list needs no lock. */

#define H3_WT_CLOSE_SESSION_CAPSULE UINT64_C(0x2843)
#define H3_WT_MAX_CLOSE_REASON 1024
/* lsquic (this baseline) has no "largest DATAGRAM payload" query: assume the
 * 1200-byte QUIC minimum minus short-header, AEAD and frame overhead. */
#define H3_WT_DATAGRAM_BUDGET (1200 - 64)

/** @brief QUIC variable-length integer size of @p v (RFC 9000 Section 16). */
static size_t h3_wt_varint_len(uint64_t v) {
    return v < 64 ? 1 : v < 16384 ? 2 : v < 1073741824 ? 4 : 8;
}

/**
 * @brief Encode @p v as a QUIC varint into @p p.
 * @return Bytes written (1, 2, 4 or 8).  @p v must be below 2^62.
 */
static size_t h3_wt_varint_write(unsigned char *p, uint64_t v) {
    size_t n = h3_wt_varint_len(v);
    for (size_t i = 0; i < n; i++) p[n - 1 - i] = (unsigned char)(v >> (8 * i));
    p[0] |= (unsigned char)((n == 1 ? 0 : n == 2 ? 1 : n == 4 ? 2 : 3) << 6);
    return n;
}

/**
 * @brief Decode a QUIC varint from @p p.
 * @return Bytes consumed, or 0 when @p len is too short.
 */
static size_t h3_wt_varint_read(const unsigned char *p, size_t len, uint64_t *out) {
    if (len == 0) return 0;
    size_t n = (size_t)1 << (p[0] >> 6);
    if (len < n) return 0;
    uint64_t v = p[0] & 0x3f;
    for (size_t i = 1; i < n; i++) v = (v << 8) | p[i];
    *out = v;
    return n;
}

/** @brief Accepted session on @p conn whose CONNECT stream id is @p id. */
static cwist_wt_handle_t *h3_wt_find_session(lsquic_conn_t *conn, uint64_t id) {
    h3_conn_ctx_t *cc = conn ? (h3_conn_ctx_t *)lsquic_conn_get_ctx(conn) : NULL;
    for (cwist_wt_handle_t *h = cc ? cc->wt_sessions : NULL; h; h = h->next_session) {
        if (h->session_id == id) return h;
    }
    return NULL;
}

/** @brief Remove @p session from its connection's session list. */
static void h3_wt_unlink_session(cwist_wt_handle_t *session) {
    h3_conn_ctx_t *cc = (h3_conn_ctx_t *)lsquic_conn_get_ctx(session->conn);
    if (!cc) return;
    for (cwist_wt_handle_t **link = &cc->wt_sessions; *link; link = &(*link)->next_session) {
        if (*link == session) {
            *link = session->next_session;
            break;
        }
    }
    session->next_session = NULL;
}

/**
 * @brief Run the app's session handler for an extended CONNECT.
 *
 * A 2xx keeps the CONNECT stream open as the session: the response goes out
 * as HEADERS without FIN.  Any other status is sent as an ordinary response
 * and the session handle is freed when the handler returns.
 */
static void h3_wt_open_session(lsquic_stream_t *stream, h3_stream_ctx_t *st,
                               cwist_http3_context *h3_ctx) {
    st->wt_dispatched = 1;
    lsquic_conn_t *conn = lsquic_stream_conn(stream);
    h3_conn_ctx_t *cc = (h3_conn_ctx_t *)lsquic_conn_get_ctx(conn);
    if (!st->res) st->res = cwist_http_response_create();
    if (!st->res) {
        lsquic_stream_close(stream);
        return;
    }
    if (!h3_wt_origin_allowed(st->req ? st->req->headers : NULL)) {
        h3_json_error(st->res, CWIST_HTTP_FORBIDDEN,
                      "{\"error\":\"webtransport origin forbidden\"}");
        st->malformed = 1;
        st->response_ready = 1;
        lsquic_stream_wantread(stream, 0);
        lsquic_stream_shutdown(stream, 0);
        lsquic_stream_wantwrite(stream, 1);
        return;
    }
    cwist_wt_handle_t *session =
        cc ? cwist_wt_handle_new(CWIST_WT_HANDLE_SESSION, stream) : NULL;
    if (!session) {
        lsquic_stream_close(stream);
        return;
    }
    session->conn = conn;
    session->session_id = lsquic_stream_id(stream);
    session->next_session = cc->wt_sessions;
    cc->wt_sessions = session;

    const cwist_http_request *outer_req = t_h3_handler_req;
    lsquic_stream_t *outer_stream = t_h3_handler_stream;
    t_h3_handler_req = st->req;
    t_h3_handler_stream = stream;
    h3_ctx->wt_handler(st->req, st->res, session);
    t_h3_handler_req = outer_req;
    t_h3_handler_stream = outer_stream;

    if (st->res->status_code >= 200 && st->res->status_code < 300) {
        st->wt_session = session;
        if (st->res->body && st->res->body->size > 0) {
            CWIST_LOG_WARN("[HTTP/3] WebTransport session response body dropped");
            cwist_sstring_assign(st->res->body, "");
        }
        cwist_http_header_add(&st->res->headers, "sec-webtransport-http3-draft", "draft02");
        st->response_ready = 1;
        lsquic_stream_wantwrite(stream, 1);
        return;
    }
    h3_wt_unlink_session(session);
    cwist_wt_handle_free(session);
    st->response_ready = 1;
    lsquic_stream_wantread(stream, 0);
    lsquic_stream_shutdown(stream, 0);
    lsquic_stream_wantwrite(stream, 1);
}

/**
 * @brief Read side of an accepted session's CONNECT stream.
 *
 * Capsules carry nothing the server acts on, so they are drained.  FIN or a
 * reset ends the session; the stream is closed and on_close frees the
 * handle.
 */
static void h3_wt_session_on_read(lsquic_stream_t *stream) {
    unsigned char buf[1024];
    ssize_t n;
    while ((n = lsquic_stream_read(stream, buf, sizeof(buf))) > 0) {
    }
    if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
        lsquic_stream_close(stream);
    }
}

/**
 * @brief Bind a peer-opened WebTransport bidi stream to its session.
 * @retval true lsquic tagged @p stream as a WebTransport stream; it is now
 *         st->wt_stream, or closed when its session is unknown.  It must
 *         not be treated as a request.
 * @retval false An ordinary request stream.
 *
 * lsquic tags the stream while its filter reads the first frame header,
 * which happens before on_read or inside the first lsquic_stream_read();
 * that read then fails without consuming payload, so nothing is lost.
 */
static bool h3_wt_adopt_stream(lsquic_stream_t *stream, h3_stream_ctx_t *st) {
    if (st->wt_stream) return true;
    if (!lsquic_stream_is_webtransport_client_bidi_stream(stream)) return false;
    int sid = lsquic_stream_get_webtransport_session_stream_id(stream);
    cwist_wt_handle_t *session =
        sid >= 0 ? h3_wt_find_session(lsquic_stream_conn(stream), (uint64_t)sid) : NULL;
    cwist_wt_handle_t *handle =
        session ? cwist_wt_handle_new(CWIST_WT_HANDLE_STREAM, stream) : NULL;
    if (!handle) {
        lsquic_stream_close(stream);
        return true;
    }
    st->wt_stream = handle;
    return true;
}

/**
 * @brief on_read for a WebTransport stream: hand it to the app's new-stream
 *        handler, which reads with cwist_webtransport_read().  Without a
 *        handler the data is discarded.
 */
static void h3_wt_stream_on_read(lsquic_stream_t *stream, h3_stream_ctx_t *st) {
    cwist_http3_context *ctx = h3_shared_ctx(lsquic_stream_conn(stream));
    if (ctx && ctx->wt_new_stream_handler) {
        ctx->wt_new_stream_handler(st->wt_stream, ctx->wt_new_stream_ctx);
        return;
    }
    unsigned char buf[4096];
    ssize_t n;
    while ((n = lsquic_stream_read(stream, buf, sizeof(buf))) > 0) {
    }
    if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
        lsquic_stream_close(stream);
    }
}

/**
 * @brief Strip a WebTransport datagram's quarter stream id.
 * @return true when @p buf belongs to an accepted session on @p conn;
 *         @p payload / @p payload_len then describe the application bytes.
 */
static bool h3_wt_datagram_payload(lsquic_conn_t *conn, const void *buf, size_t len,
                                   const void **payload, size_t *payload_len) {
    h3_conn_ctx_t *cc = (h3_conn_ctx_t *)lsquic_conn_get_ctx(conn);
    if (!cc || !cc->wt_sessions) return false;
    uint64_t quarter = 0;
    size_t n = h3_wt_varint_read((const unsigned char *)buf, len, &quarter);
    if (n == 0 || quarter > (UINT64_MAX >> 2) || !h3_wt_find_session(conn, quarter << 2)) {
        return false;
    }
    *payload = (const unsigned char *)buf + n;
    *payload_len = len - n;
    return true;
}
#endif /* CWIST_WT_STOCK_LSQUIC */

/**
 * @brief on_read callback: consume the request and dispatch it.
 *
 * Bodies are accumulated up to CWIST_HTTP_MAX_BODY_SIZE (413 beyond that);
 * sequenced bodies go through h3_seq_append_and_feed() and are only
 * dispatched when the assembler produces a complete payload.  On FIN the
 * request handler runs (with the 0-RTT replay guard for non-idempotent
 * methods while the handshake is in progress), then the response is armed
 * for writing.  Malformed requests get an inline 400 without dispatch.
 * Fatal read/allocation errors reset the stream.
 */
#ifdef CWIST_WT_SESSION_API
/* --- Datagram channel (CWIST_HTTP3_DATAGRAM_PROTOCOL) -----------------------
 * With HTTP Datagrams negotiated, every DATAGRAM frame carries a quarter
 * stream ID (RFC 9297 Section 2.1). A client that uses raw datagrams next to
 * WebTransport opens one extended CONNECT stream with :protocol
 * "cwist-datagram"; the server answers 200, keeps the stream open, and from
 * then on delivers HTTP Datagrams on it to datagram_cb and sends
 * cwist_http3_send_datagram() payloads on it. WebTransport datagrams are
 * bound to their own session stream, so the two never mix. */

static void h3_dgc_free_queue(h3_dgram_node_t *n) {
    h3_dgram_free_list(n);
}

/** @brief HTTP Datagram on the channel: hand the payload to datagram_cb. */
static void h3_dgc_on_dg_read(lsquic_stream_t *stream, lsquic_stream_ctx_t *h, const void *buf,
                              size_t len) {
    (void)h;
    lsquic_conn_t *conn = lsquic_stream_conn(stream);
    cwist_http3_context *ctx = h3_shared_ctx(conn);
    if (!ctx || !buf || len == 0) return;
    if (ctx->datagram_conn_cb) {
        ctx->datagram_conn_cb(conn, buf, len, ctx->datagram_conn_user_ctx);
    } else if (ctx->datagram_cb) {
        ctx->datagram_cb(buf, len, ctx->datagram_user_ctx);
    }
}

/** @brief Channel ready to send: emit the oldest queued payload. */
static int h3_dgc_on_dg_write(lsquic_stream_t *stream, lsquic_stream_ctx_t *h, size_t max_payload,
                              lsquic_http_dg_consume_f consume) {
    (void)h;
    h3_conn_ctx_t *cc = (h3_conn_ctx_t *)lsquic_conn_get_ctx(lsquic_stream_conn(stream));
    if (!cc) return -1;
    pthread_mutex_lock(&cc->dgram_lock);
    h3_dgram_node_t *n = cc->dgc_head;
    if (n) {
        cc->dgc_head = n->next;
        if (!cc->dgc_head) cc->dgc_tail = NULL;
        h3_dgram_unaccount_locked(cc, n);
    }
    if (!cc->dgc_head) lsquic_stream_want_http_dg_write(stream, 0);
    pthread_mutex_unlock(&cc->dgram_lock);
    if (!n) return -1;
    /* Raw datagram semantics: unreliable, never re-framed as a capsule. A
     * payload that no longer fits (path MTU shrank) is dropped whole. */
    int rc = -1;
    if (n->len <= max_payload) {
        rc = consume(stream, n->data, n->len, LSQUIC_HTTP_DG_SEND_DATAGRAM);
    }
    free(n);
    return rc;
}

static const struct lsquic_http_dg_if h3_dgc_if = {
    .on_http_dg_write = h3_dgc_on_dg_write,
    .on_http_dg_read = h3_dgc_on_dg_read,
};

static void h3_dgc_detach(lsquic_stream_t *stream);

/** @brief Answer a datagram-channel CONNECT and bind the stream as the channel. */
static void h3_dgc_accept(lsquic_stream_t *stream, h3_stream_ctx_t *st) {
    lsquic_conn_t *conn = lsquic_stream_conn(stream);
    cwist_http3_context *ctx = h3_shared_ctx(conn);
    h3_conn_ctx_t *cc = (h3_conn_ctx_t *)lsquic_conn_get_ctx(conn);
    const char *status = "200";
    bool bind = false;
    if (!ctx || !cc || !(ctx->datagram_cb || ctx->datagram_conn_cb) ||
        lsquic_stream_get_max_http_dg_size(stream) == 0) {
        status = "501"; /* no datagram consumer, or HTTP Datagrams not negotiated */
    } else {
        pthread_mutex_lock(&cc->dgram_lock);
        if (cc->dgc_stream) {
            status = "409"; /* one channel per connection */
        } else {
            bind = true;
        }
        pthread_mutex_unlock(&cc->dgram_lock);
    }

    struct lsxpack_header hdr_arr[1];
    char hbuf[64];
    h3_hdr_out hdrs = {.arr = hdr_arr, .max = 1, .buf = hbuf, .cap = sizeof(hbuf)};
    h3_hdr_out_add_str(&hdrs, ":status", status);
    lsquic_http_headers_t headers = {.count = (int)hdrs.count, .headers = hdr_arr};
    if (lsquic_stream_send_headers(stream, &headers, !bind) != 0) {
        if (bind) h3_dgc_detach(stream);
        lsquic_stream_close(stream);
        return;
    }
    if (!bind) {
        lsquic_stream_shutdown(stream, 1);
        lsquic_stream_wantread(stream, 0);
        return;
    }
    /* Outside on_write the header block only reaches the stream buffer, and
     * the channel never sends FIN to push it out. Publish cc->dgc_stream only
     * after send_headers() succeeds and the HTTP Datagram interface is set, so
     * off-thread senders never queue datagrams onto an unestablished channel. */
    lsquic_stream_flush(stream);
    st->dgc_taken = 1;
    lsquic_stream_set_http_dg_if(stream, &h3_dgc_if);
    lsquic_stream_wantwrite(stream, 0);
    lsquic_stream_wantread(stream, 1); /* to notice the peer closing it */
    pthread_mutex_lock(&cc->dgram_lock);
    cc->dgc_stream = stream;
    pthread_mutex_unlock(&cc->dgram_lock);
}

/** @brief Channel stream readable: it carries no body; discard and watch for FIN/error. */
static void h3_dgc_on_read(lsquic_stream_t *stream) {
    unsigned char buf[512];
    ssize_t n;
    while ((n = lsquic_stream_read(stream, buf, sizeof(buf))) > 0) {
    }
    if (n == 0) {
        lsquic_stream_wantread(stream, 0);
        lsquic_stream_shutdown(stream, 1);
    } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        lsquic_stream_wantread(stream, 0);
        h3_dgc_detach(stream);
        lsquic_stream_close(stream);
    }
}

/** @brief Channel stream closed: unbind it and drop what was queued for it. */
static void h3_dgc_detach(lsquic_stream_t *stream) {
    h3_conn_ctx_t *cc = (h3_conn_ctx_t *)lsquic_conn_get_ctx(lsquic_stream_conn(stream));
    if (!cc) return;
    pthread_mutex_lock(&cc->dgram_lock);
    h3_dgram_node_t *q = NULL;
    if (cc->dgc_stream == stream) {
        cc->dgc_stream = NULL;
        q = cc->dgc_head;
        cc->dgc_head = cc->dgc_tail = NULL;
        for (h3_dgram_node_t *n = q; n; n = n->next) h3_dgram_unaccount_locked(cc, n);
    }
    pthread_mutex_unlock(&cc->dgram_lock);
    h3_dgc_free_queue(q);
}

/**
 * @brief Route a cwist_http3_send_datagram() payload through the channel;
 *        dgram_lock held.
 * @param local On the engine thread: check the size and arm lsquic now.
 *        Otherwise the size is left to h3_dgc_on_dg_write(), which drops a
 *        payload that does not fit, and the caller posts a kick.
 * @return 0 queued on the channel, -1 refused (too large for the channel,
 *         queue full or out of memory), 1 no channel: use the raw DATAGRAM
 *         path.
 */
static int h3_dgc_send_locked(h3_conn_ctx_t *cc, const void *prefix, size_t prefix_len,
                              const void *data, size_t len, bool local) {
    lsquic_stream_t *stream = cc->dgc_stream;
    if (!stream) return 1;
    if (len > SIZE_MAX - prefix_len) return -1;
    size_t total = prefix_len + len;
    if (local && total > lsquic_stream_get_max_http_dg_size(stream)) return -1;
    if (!h3_dgram_room_locked(cc, total)) return -1;
    h3_dgram_node_t *node = h3_dgram_node_new_prefixed(prefix, prefix_len, data, len);
    if (!node) return -1;
    h3_dgram_append_locked(cc, &cc->dgc_head, &cc->dgc_tail, node);
    if (local) lsquic_stream_want_http_dg_write(stream, 1);
    return 0;
}
#endif /* CWIST_WT_SESSION_API */

#ifdef CWIST_WT_SESSION_API
/**
 * @brief Accept a WebTransport extended CONNECT as soon as its header block
 *        is in (session API backend).
 *
 * The client keeps the CONNECT stream open for the whole session, and FIN
 * on it ends the session, so waiting for end of stream (as this backend
 * used to) meant browsers never got a response. On success lsquic's
 * WebTransport layer owns the stream: its read side stays open for
 * capsules such as CLOSE_WEBTRANSPORT_SESSION. On failure the handler's
 * non-2xx status, or 500, is sent as an ordinary response.
 */
static void h3_wt_session_accept(lsquic_stream_t *stream, h3_stream_ctx_t *st) {
    if (!st->res) st->res = cwist_http_response_create();
    if (!st->res) {
        lsquic_stream_close(stream);
        return;
    }
    if (!h3_wt_origin_allowed(st->req ? st->req->headers : NULL)) {
        h3_json_error(st->res, CWIST_HTTP_FORBIDDEN,
                      "{\"error\":\"webtransport origin forbidden\"}");
        st->malformed = 1;
        st->response_ready = 1;
        lsquic_stream_wantread(stream, 0);
        lsquic_stream_shutdown(stream, 0);
        lsquic_stream_wantwrite(stream, 1);
        return;
    }
    char *host = cwist_http_header_get(st->req->headers, "host");
    char *origin = cwist_http_header_get(st->req->headers, "origin");
    struct lsquic_wt_connect_info info = {
        .wtci_authority = host,
        .wtci_path = st->req->path ? st->req->path->data : NULL,
        .wtci_origin = origin,
        .wtci_protocol = NULL,
        .wtci_draft = lsquic_wt_peer_draft(lsquic_stream_conn(stream)),
    };
    struct lsquic_wt_accept_params params = {
        .wtap_status = LSQUIC_WTAP_STATUS_DEFAULT,
        .wtap_wt_if = &cwist_h3_wt_if,
        .wtap_wt_if_ctx = st,
        .wtap_connect_info = &info,
        .wtap_datagram_send_mode = LSQUIC_HTTP_DG_SEND_DEFAULT,
    };
    st->wt_taken = 1;
    if (lsquic_wt_accept(stream, &params) == 0) {
        lsquic_stream_flush(stream);
        return;
    }
    st->wt_taken = 0;
    /* Accept failed or app rejected: preserve a non-2xx status set by
     * wt_handler; otherwise answer 500. */
    if (st->res->status_code >= 200 && st->res->status_code < 300) {
        CWIST_LOG_WARN("[HTTP/3] WebTransport accept failed; answering 500");
        st->res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        if (st->res->body && st->res->body->size == 0) {
            cwist_sstring_assign(st->res->body, "{\"error\":\"webtransport accept failed\"}");
        }
        if (st->res->headers) {
            cwist_http_header_add(&st->res->headers, "Content-Type", "application/json");
        }
    }
    st->malformed = 1; /* never dispatched to the request handler */
    st->response_ready = 1;
    lsquic_stream_wantread(stream, 0);
    lsquic_stream_shutdown(stream, 0);
    lsquic_stream_wantwrite(stream, 1);
}
#endif

static void cwist_h3_on_read(lsquic_stream_t *stream, lsquic_stream_ctx_t *st_h) {
    h3_stream_ctx_t *st = (h3_stream_ctx_t *)st_h;
    if (!st) return;

    h3_conn_ctx_t *rd_cc = (h3_conn_ctx_t *)lsquic_conn_get_ctx(lsquic_stream_conn(stream));
    if (!rd_cc || rd_cc->tls_early) {
        st->early_seen = 1;
    }

    unsigned char buf[8192];
    ssize_t nread;

#ifdef CWIST_WT_STOCK_LSQUIC
    if (h3_wt_adopt_stream(stream, st)) {
        if (st->wt_stream) h3_wt_stream_on_read(stream, st);
        return;
    }
    if (st->wt_session) {
        h3_wt_session_on_read(stream);
        return;
    }
#endif
#ifdef CWIST_WT_SESSION_API
    if (st->dgc_taken) {
        h3_dgc_on_read(stream);
        return;
    }
#endif
    h3_process_stream_headers(stream, st);
    if (st->malformed) return;
#ifdef CWIST_WT_SESSION_API
    /* The channel never ends its request, so it opens on its header block.
     * Extended CONNECT is not a safe 0-RTT method (RFC 8470 section 5.2). */
    if (st->headers_done && st->is_dgram_channel) {
        cwist_http3_context *h3_ctx = h3_shared_ctx(lsquic_stream_conn(stream));
        if (h3_stream_is_early_data(h3_ctx, rd_cc, st)) {
            h3_reject_too_early(stream, st);
            return;
        }
        h3_dgc_accept(stream, st);
        return;
    }
    /* Likewise a WebTransport session: accept on the header block, never
     * wait for FIN (lsquic's reference server does the same). */
    if (st->headers_done && st->is_webtransport) {
        if (st->wt_taken) return;
        cwist_http3_context *h3_ctx = h3_shared_ctx(lsquic_stream_conn(stream));
        if (h3_ctx && h3_ctx->wt_handler) {
            if (h3_stream_is_early_data(h3_ctx, rd_cc, st)) {
                h3_reject_too_early(stream, st);
                return;
            }
            h3_wt_session_accept(stream, st);
            return;
        }
    }
#endif
#ifdef CWIST_WT_STOCK_LSQUIC
    /* An extended CONNECT never sends FIN, so the session is opened as soon
     * as its header block is in rather than at end of stream. */
    if (st->headers_done && st->is_webtransport && !st->wt_dispatched) {
        cwist_http3_context *h3_ctx = h3_shared_ctx(lsquic_stream_conn(stream));
        if (h3_ctx && h3_ctx->wt_handler) {
            if (h3_stream_is_early_data(h3_ctx, rd_cc, st)) {
                h3_reject_too_early(stream, st);
                return;
            }
            h3_wt_open_session(stream, st, h3_ctx);
            return;
        }
    }
#endif
    /* A CONNECT nothing above took over: refuse it now, since the stream
     * may never end (RFC 9114 section 4.4, RFC 9220 section 3). */
    if (st->headers_done && st->is_connect && !st->response_ready) {
        h3_reject_connect(stream, st);
        return;
    }

    if (st->headers_done && st->has_content_length &&
        st->req->content_length > CWIST_HTTP_MAX_BODY_SIZE) {
        /* The declared length alone is over the cap: answer 413 now
         * instead of buffering up to the cap first. */
        h3_reject_too_large(stream, st);
        return;
    }

    while ((nread = h3_read_body(stream, st, buf, sizeof(buf))) > 0) {
        if (st->sequenced_data) {
            int seq_rc = h3_seq_append_and_feed(st, buf, (size_t)nread);
            if (seq_rc == -2) {
                h3_reject_body_budget(stream, st);
                return;
            }
            if (seq_rc != 0) {
                lsquic_stream_close(stream);
                return;
            }
            continue;
        }
        size_t need = st->body_len + (size_t)nread;
        if (need > CWIST_HTTP_MAX_BODY_SIZE) {
            /* Body too large: answer 413 with a small JSON body instead of a
             * bare stream close, so the client sees an explicit status
             * (RFC 9110 Section 15.5.14). */
            h3_reject_too_large(stream, st);
            return;
        }
        if (need > st->body_cap) {
            size_t new_cap = st->body_cap ? st->body_cap * 2 : 4096;
            while (new_cap < need) new_cap *= 2;
            /* need <= CWIST_HTTP_MAX_BODY_SIZE here; doubling must not
             * overshoot it (a 10 MiB body used to take 16 MiB). */
            if (new_cap > CWIST_HTTP_MAX_BODY_SIZE) new_cap = CWIST_HTTP_MAX_BODY_SIZE;
            size_t grow = new_cap - st->body_cap;
            if (!h3_body_charge(st, grow)) {
                /* The connection already buffers as much request body as
                 * it may: refuse this request (503) and stop reading it. */
                h3_reject_body_budget(stream, st);
                return;
            }
            char *tmp = realloc(st->body, new_cap);
            if (!tmp) {
                lsquic_stream_close(stream);
                return;
            }
            st->body = tmp;
            st->body_cap = new_cap;
        }
        memcpy(st->body + st->body_len, buf, (size_t)nread);
        st->recv_xor ^= h3_xor_bytes((const unsigned char *)buf, (size_t)nread);
        st->body_len += (size_t)nread;
    }

    if (nread == H3_READ_REFUSED) return;
    if (nread == 0) {
        /* End of stream (FIN received) */
        h3_process_stream_headers(stream, st);

        if (st->malformed) return;

        if (!st->headers_done) {
            /* The stream ended before a header section. */
            h3_reject_incomplete_request(stream, st);
            return;
        }

        const char *body_data = st->body;
        size_t body_len = st->body_len;
        if (st->sequenced_data) {
            const uint8_t *assembled = NULL;
            size_t assembled_len = 0;
            if (st->seq_len != 0 || !st->body_assembler ||
                !cwist_seq_assembler_get_data(st->body_assembler, &assembled, &assembled_len)) {
                /* Do not dispatch a partial request. */
                st->res = cwist_http_response_create();
                if (st->res) {
                    cwist_http_header_add(&st->res->headers, "x-cwist-retry", "1");
                    h3_json_error(st->res, CWIST_HTTP_BAD_REQUEST,
                                  "{\"error\":\"incomplete sequenced body, retry\"}");
                }
                st->response_ready = 1;
                lsquic_stream_wantread(stream, 0);
                lsquic_stream_shutdown(stream, 0);
                lsquic_stream_wantwrite(stream, 1);
                return;
            }
            /* Read the body straight from the assembler (charged to the
             * budget) instead of copying it into another, uncharged buffer
             * first; h3_body_release() below frees it. */
            body_data = (const char *)assembled;
            body_len = assembled_len;
        }

        if (st->has_content_length) {
            enum LSQUIC_CONN_STATUS status = lsquic_conn_status(lsquic_stream_conn(stream), NULL, 0);
            if (status != LSCONN_ST_CONNECTED && status != LSCONN_ST_HSK_IN_PROGRESS) {
                lsquic_stream_close(stream);
                return;
            }
        }
        if (st->has_content_length && st->req->content_length != body_len) {
            h3_reject_malformed_request(stream, st);
            return;
        }
        if (body_len > 0 && st->req && st->req->body) {
            cwist_error_t body_err = cwist_sstring_assign_len(st->req->body, body_data, body_len);
            if (!cwist_error_is_ok(&body_err)) {
                cwist_error_dispose(&body_err);
                if (st->res) cwist_http_response_destroy(st->res);
                st->res = cwist_http_response_create();
                if (st->res)
                    h3_json_error(st->res, CWIST_HTTP_INTERNAL_ERROR,
                                  "{\"error\":\"request body allocation failed\"}");
                st->response_ready = 1;
                lsquic_stream_wantread(stream, 0);
                lsquic_stream_shutdown(stream, 0);
                lsquic_stream_wantwrite(stream, 1);
                return;
            }
            cwist_error_dispose(&body_err);
        }
        /* The request owns a copy now; drop the receive buffer and its
         * share of the connection's body budget. */
        h3_body_release(st);

        st->res = cwist_http_response_create();
        if (st->res && st->req) {
            cwist_http3_context *h3_ctx = h3_shared_ctx(lsquic_stream_conn(stream));
            if (h3_ctx && h3_ctx->handler) {
                /* 0-RTT replay guard: a request that completes before the
                 * TLS handshake does arrived (at least partly) as early data
                 * (cc->tls_early, see h3_early_note()). lsquic_conn_status()
                 * cannot tell: it reads CONNECTED once early data is
                 * accepted. A connection without a context is treated as
                 * early. */
                h3_conn_ctx_t *ecc =
                    (h3_conn_ctx_t *)lsquic_conn_get_ctx(lsquic_stream_conn(stream));
                bool is_early_data = h3_stream_is_early_data(h3_ctx, ecc, st);
                if (is_early_data && !h3_early_request_allowed(ecc, st->req, body_len)) {
                    /* RFC 8470 section 5.2: refuse replayable early data the
                     * policy does not allow, so the client retries after
                     * the handshake.  Attach a
                     * body: without one the response goes out as HEADERS+FIN
                     * with no content-length, which some clients surface as
                     * an empty (0-byte) reply instead of status 425. */
                    h3_json_error(st->res, 425 /* Too Early */,
                                  "{\"error\":\"too early, retry after handshake\"}");
                } else {
                    struct cwist_h3_async_queue *aq =
                        (struct cwist_h3_async_queue *)h3_ctx->async_queue;
                    struct cwist_h3_pending *pending = aq ? h3_pending_new(st) : NULL;
                    h3_conn_ctx_t *cc = (h3_conn_ctx_t *)lsquic_conn_get_ctx(lsquic_stream_conn(stream));
                    cwist_tls_info_h3_set(st->req, cc ? cc->tls_group : 0);
                    cwist_async_h3_begin(st->req, aq, pending);
                    const cwist_http_request *outer_req = t_h3_handler_req;
                    lsquic_stream_t *outer_stream = t_h3_handler_stream;
                    t_h3_handler_req = st->req;
                    t_h3_handler_stream = stream;
                    h3_ctx->handler(h3_ctx->user_ctx, st->req, st->res);
                    t_h3_handler_req = outer_req;
                    t_h3_handler_stream = outer_stream;
                    bool deferred = cwist_async_h3_end();
                    cwist_tls_info_h3_clear();
                    if (st->sse_handle) {
                        /* Live SSE took over the response stream; release the
                         * unused defer token and let on_write emit headers and
                         * stream SSE chunks. */
                        cwist_h3_pending_release(pending);
                        st->response_ready = 1;
                        lsquic_stream_wantread(stream, 0);
                        lsquic_stream_shutdown(stream, 0);
                        lsquic_stream_wantwrite(stream, 1);
                        return;
                    }
                    if (deferred) {
                        /* req/res now belong to the cwist_async; the drain
                         * reattaches the finished pair. Keep reading off. */
                        cwist_http_request *dreq = st->req;
                        cwist_http_response *dres = st->res;
                        st->req = NULL;
                        st->res = NULL;
                        st->pending = pending;
                        lsquic_stream_wantread(stream, 0);
                        lsquic_stream_shutdown(stream, 0);
                        lsquic_stream_wantwrite(stream, 0);
                        /* static_http3_route_bridge() in app.c sets
                         * req->app = user_ctx and acknowledges the defer
                         * itself. Direct cwist_http3_server_loop() callers
                         * cannot call internal dispatch helpers, so take and
                         * acknowledge their pending defer here. */
                        if (!(dreq->app && dreq->app == h3_ctx->user_ctx)) {
                            cwist_async *async_h = cwist_async_dispatch_take(dres);
                            if (async_h) cwist_async_dispatch_ack(async_h);
                        }
                        return;
                    }
                    cwist_h3_pending_release(pending);
                }
            }
        }
        st->response_ready = 1;
        lsquic_stream_wantread(stream, 0);
        lsquic_stream_shutdown(stream, 0);
        lsquic_stream_wantwrite(stream, 1);
    } else if (nread < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
#ifdef CWIST_WT_STOCK_LSQUIC
        /* The read that runs lsquic's frame filter over a WebTransport
         * stream's signal fails; the stream is tagged by then. */
        if (h3_wt_adopt_stream(stream, st)) {
            if (st->wt_stream) h3_wt_stream_on_read(stream, st);
            return;
        }
#endif
        /* A stream that ends (lsquic fails the read with EBADMSG) before a
         * header section arrived is an incomplete request (RFC 9114
         * section 4.1). A peer reset needs no answer. */
        if (!st->headers_done && errno != ECONNRESET) {
            h3_reject_incomplete_request(stream, st);
            return;
        }
        lsquic_stream_close(stream);
    }
}

/**
 * @brief Whether a content-length value is a non-empty run of digits
 *        (RFC 9110 Section 8.6).  Anything else from a handler (whitespace,
 *        junk, negative, empty) is rejected rather than forwarded into the
 *        response headers.
 */
static bool h3_content_length_is_valid(const char *cl) {
    if (!cl || cl[0] < '0' || cl[0] > '9') return false;
    for (const char *p = cl + 1; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
    }
    return true;
}

/**
 * @brief Whether a status code forbids a response body (RFC 9114 Section
 *        4.1.2: 1xx/204/205/304); content-length on them would make the message
 *        malformed at connection level.
 */
static bool h3_status_forbids_body(int status_code) {
    return (status_code >= 100 && status_code < 200) || status_code == 204 || status_code == 205 ||
           status_code == 304;
}

/**
 * @brief Upper bound of the response header block for @p res: field count
 *        and bytes, as h3_hdr_out lays them out (name, 2 spare bytes, value).
 */
static void h3_response_header_need(const cwist_http_response *res, size_t *count,
                                    size_t *bytes) {
    /* :status, content-length and content-type: the values sent for the
     * latter two are at most as long as the handler's own fields counted
     * below, or a computed length that fits in 64 bytes. */
    size_t n = 3, sz = 3 * 64;
    for (const cwist_http_header_node *node = res->headers; node; node = node->next) {
        n++;
        sz += (node->key ? node->key->size + 1 : 0) + 2 + (node->value ? node->value->size : 0);
    }
    *count = n;
    *bytes = sz;
}

/**
 * @brief Append one handler response field to @p hdrs, normalized.
 * @param scratch Buffer of at least @p nlen + 1 bytes for the lowercase name.
 * @retval 1 Added, or skipped on purpose (invalid name or value,
 *           content-length/content-type sent separately, a connection field).
 * @retval 0 No room left in @p hdrs.
 * @retval -1 The field is too long for lsxpack to encode.
 */
static int h3_add_user_header(h3_hdr_out *hdrs, const cwist_http_header_node *node,
                              char *h3_name, size_t nlen) {
    if (cwist_http3_normalize_response_header_name(node->key->data, h3_name, nlen + 1) != 0 ||
        strlen(node->value->data) != node->value->size ||
        !cwist_http3_response_header_value_is_safe(node->value->data))
        return 1;
    if (strcmp(h3_name, "content-length") == 0 || strcmp(h3_name, "content-type") == 0) return 1;
    /* RFC 9114 section 4.2: connection-specific fields are malformed in
     * HTTP/3; te is only allowed with the value "trailers". */
    if (strcmp(h3_name, "connection") == 0 || strcmp(h3_name, "keep-alive") == 0 ||
        strcmp(h3_name, "proxy-connection") == 0 || strcmp(h3_name, "transfer-encoding") == 0 ||
        strcmp(h3_name, "upgrade") == 0 ||
        (strcmp(h3_name, "te") == 0 && strcasecmp(node->value->data, "trailers") != 0))
        return 1;
    /* Leading and trailing whitespace is not part of a field value
     * (RFC 9110 section 5.5) and HTTP/3 peers reject it. */
    const char *v = node->value->data;
    size_t vlen = node->value->size;
    while (vlen > 0 && (v[0] == ' ' || v[0] == '\t')) v++, vlen--;
    while (vlen > 0 && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t')) vlen--;
    nlen = strlen(h3_name); /* a key with an embedded NUL ends there */
    if (nlen > LSXPACK_MAX_STRLEN - 2 || vlen > LSXPACK_MAX_STRLEN) {
        CWIST_LOG_ERROR("[HTTP/3] response header '%s' is too long to encode", h3_name);
        return -1;
    }
    return h3_hdr_out_add(hdrs, h3_name, nlen, v, vlen) ? 1 : 0;
}

/**
 * @brief Build and send the response HEADERS frame (write state 0).
 *
 * Coerces an invalid status to 500, computes content-length from the body
 * actually sent, drops RFC 9114-forbidden connection fields, and finishes
 * empty-body responses with an explicit shutdown(1) because the sendmsg eos
 * flag is ignored for IETF QUIC. Every remaining handler field is sent; the
 * block is sized to fit them rather than silently truncated. On failure the
 * stream is reset.
 */
/* Materialize a cwist_http_response_stream_*() buffer (HTTP/1.1 chunked or
 * HTTP/1.0 raw bytes stored in res->stream_buf) into res->body so HTTP/3 can
 * announce the exact unchunked content-length and send DATA frames (#1867). */
static bool h3_materialize_stream_body(cwist_http_response *res) {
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

static void h3_write_response_headers(lsquic_stream_t *stream, h3_stream_ctx_t *st) {
    /* Small responses build their header block on the stack; anything
     * bigger (many Set-Cookie fields, a large CSP) gets a heap block sized
     * to fit, instead of dropping the fields that do not fit. */
    struct lsxpack_header stack_arr[H3_MAX_RESPONSE_HEADERS];
    char stack_buf[H3_RESPONSE_HEADER_BUF_SIZE];
    if (st->res && st->res->stream_mode && !h3_materialize_stream_body(st->res)) {
        lsquic_stream_close(stream);
        return;
    }
    size_t need_count = 0, need_bytes = 0;
    h3_response_header_need(st->res, &need_count, &need_bytes);
    h3_hdr_out hdrs = {
        .arr = stack_arr, .max = H3_MAX_RESPONSE_HEADERS, .buf = stack_buf, .cap = sizeof(stack_buf)};
    struct lsxpack_header *heap_arr = NULL;
    char *heap_buf = NULL;
    if (need_count > hdrs.max) {
        if (need_count <= SIZE_MAX / sizeof(*heap_arr))
            heap_arr = (struct lsxpack_header *)cwist_alloc(need_count * sizeof(*heap_arr));
        hdrs.arr = heap_arr;
        hdrs.max = need_count;
    }
    if (need_bytes > hdrs.cap) {
        heap_buf = (char *)cwist_alloc(need_bytes);
        hdrs.buf = heap_buf;
        hdrs.cap = need_bytes;
    }
    if (!hdrs.arr || !hdrs.buf) {
        CWIST_LOG_ERROR("[HTTP/3] out of memory for %zu response header bytes", need_bytes);
        goto fail;
    }

    bool bodyless = h3_status_forbids_body(st->res->status_code);
    bool is_head = st->req && st->req->method == CWIST_HTTP_HEAD;

    /* Handler attached a body source that cannot produce bytes
     * (NULL pointer body / invalid file fd with a non-zero length).
     * Sending HEADERS would announce (or imply) a body we cannot
     * deliver; close the stream so the client sees an explicit error
     * instead of a silent empty 200. */
    if (!bodyless && !is_head &&
        ((st->res->is_ptr_body && !st->res->ptr_body && st->res->ptr_body_len > 0) ||
         (st->res->use_file_stream && st->res->file_stream_fd < 0 &&
          st->res->file_stream_len > 0))) {
        CWIST_LOG_WARN("[HTTP/3] unusable response body source; resetting stream");
        goto fail;
    }

    /* :status */
    if (st->res->status_code < 200 || st->res->status_code > 999) {
        /* RFC 9110 Section 15: a final response needs a status in
         * 200-999 (RFC 9114 Section 4.1.2 requires three digits).
         * A handler that leaves the status unset, picks 1xx (an
         * interim response, illegal as the complete answer), or an
         * out-of-range value gets coerced to 500 instead of putting
         * a malformed :status on the wire. */
        CWIST_LOG_WARN("[HTTP/3] invalid status %d; coercing to 500", st->res->status_code);
        st->res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        bodyless = false;
        if (!is_head && st->res->body && st->res->body->size == 0 && !st->res->is_ptr_body &&
            !st->res->use_file_stream) {
            cwist_sstring_assign(st->res->body, "{\"error\":\"internal server error\"}");
        }
    }
    int status_code = st->res->status_code;
    char status_str[16];
    snprintf(status_str, sizeof(status_str), "%d", status_code);
    if (!h3_hdr_out_add_str(&hdrs, ":status", status_str)) goto overflow;

    /* content-length */
    size_t body_len = 0;
    if (st->res->use_file_stream) {
        if (st->res->file_stream_fd >= 0) body_len = st->res->file_stream_len;
    } else if (st->res->is_ptr_body)
        body_len = st->res->ptr_body ? st->res->ptr_body_len : 0;
    else if (st->res->body)
        body_len = st->res->body->size;

    const char *user_cl =
        st->res->headers ? cwist_http_header_get(st->res->headers, "content-length") : NULL;

    if (!bodyless && (body_len > 0 || is_head)) {
        /* For HEAD, content-length describes the would-be GET body: keep
         * the handler-provided value when present (e.g. static file size
         * with an empty body), otherwise compute it like a GET.  For all
         * other methods the computed body length is authoritative: it is
         * exactly what the write path below will send, so trusting a
         * divergent handler value would announce bytes never delivered. */
        char cl_str[32];
        const char *cl_val = NULL;
        if (is_head && user_cl) {
            if (h3_content_length_is_valid(user_cl)) {
                cl_val = user_cl;
            } else {
                /* Malformed handler content-length must not reach the
                 * wire; fall back to the computed body length. */
                CWIST_LOG_WARN("[HTTP/3] dropping invalid HEAD content-length '%s'", user_cl);
            }
        }
        if (!cl_val) {
            snprintf(cl_str, sizeof(cl_str), "%zu", body_len);
            cl_val = cl_str;
        }
        if (cl_val[0] != '\0' && !h3_hdr_out_add_str(&hdrs, "content-length", cl_val))
            goto overflow;
    } else if (status_code == CWIST_HTTP_NOT_MODIFIED && user_cl &&
               h3_content_length_is_valid(user_cl)) {
        /* RFC 9110 section 15.4.5: 304 Not Modified preserves representation
         * metadata such as Content-Length without sending a message body. */
        if (!h3_hdr_out_add_str(&hdrs, "content-length", user_cl)) goto overflow;
    }

    /* content-type (preserve on non-bodyless responses including 0-byte bodies,
     * on HEAD requests, and on 304 Not Modified metadata per RFC 9110 §15.4.5) */
    if (st->res->headers && (!bodyless || status_code == CWIST_HTTP_NOT_MODIFIED || is_head)) {
        char *ct = cwist_http_header_get(st->res->headers, "content-type");
        if (ct && cwist_http3_response_header_value_is_safe(ct)) {
            size_t ct_len = strlen(ct);
            while (ct_len > 0 && (ct[0] == ' ' || ct[0] == '\t')) ct++, ct_len--;
            while (ct_len > 0 && (ct[ct_len - 1] == ' ' || ct[ct_len - 1] == '\t')) ct_len--;
            if (ct_len > 0) {
                if (ct_len > LSXPACK_MAX_STRLEN) {
                    CWIST_LOG_ERROR("[HTTP/3] response header 'content-type' is too long to encode");
                    goto fail;
                }
                if (!h3_hdr_out_add(&hdrs, "content-type", 12, ct, ct_len)) goto overflow;
            }
        }
    }

    /* user headers (skip content-length/content-type already handled) */
    for (cwist_http_header_node *node = st->res->headers; node; node = node->next) {
        if (!node->key || !node->key->data || node->key->size == 0 || !node->value ||
            !node->value->data)
            continue;
        /* Long names get a heap scratch buffer instead of being dropped. */
        size_t nlen = node->key->size;
        char name_buf[256];
        char *h3_name = nlen < sizeof(name_buf) ? name_buf : (char *)cwist_alloc(nlen + 1);
        if (!h3_name) {
            CWIST_LOG_ERROR("[HTTP/3] out of memory for a response header name");
            goto fail;
        }
        int added = h3_add_user_header(&hdrs, node, h3_name, nlen);
        if (h3_name != name_buf) cwist_free(h3_name);
        if (added < 0) goto fail;
        if (added == 0) goto overflow;
    }

    bool empty_ok = false;
#ifdef CWIST_WT_STOCK_LSQUIC
    empty_ok = st->wt_session != NULL;
#endif
    if (status_code == CWIST_HTTP_OK && !bodyless && !is_head && body_len == 0 && !empty_ok) {
        /* Legal per RFC 9110, but a 200 with no body and no
         * content-length usually means a handler forgot to assign one;
         * make it diagnosable in the logs. */
        CWIST_LOG_WARN("[HTTP/3] handler produced 200 with empty body");
    }

    size_t initial_body_len = 0;
    if (st->res->use_file_stream && st->res->file_stream_fd >= 0) {
        initial_body_len = st->res->file_stream_len;
    } else if (st->res->is_ptr_body && st->res->ptr_body) {
        initial_body_len = st->res->ptr_body_len;
    } else if (st->res->body) {
        initial_body_len = st->res->body->size;
    }
    int eos = (bodyless || is_head || initial_body_len == 0) ? 1 : 0;
#ifdef CWIST_WT_STOCK_LSQUIC
    if (st->wt_session) eos = 0;
#endif

    lsquic_http_headers_t headers = {
        .count = (unsigned)hdrs.count,
        .headers = hdrs.arr,
    };
    int sent = lsquic_stream_send_headers(stream, &headers, eos);
    int send_errno = errno;
    cwist_free(heap_arr);
    cwist_free(heap_buf);
    if (sent != 0) {
        if (send_errno == EAGAIN || send_errno == EWOULDBLOCK) {
            lsquic_stream_wantwrite(stream, 1);
            return;
        }
        if (send_errno == EMSGSIZE) {
            /* Over the client's SETTINGS_MAX_FIELD_SECTION_SIZE: it SHOULD
             * NOT be sent (RFC 9114 section 4.2.2). */
            CWIST_LOG_WARN("[HTTP/3] response headers exceed the client's limit; stream reset");
            lsquic_stream_reset(stream, H3_INTERNAL_ERROR);
            return;
        }
        lsquic_stream_close(stream);
        return;
    }
#ifdef CWIST_WT_STOCK_LSQUIC
    if (st->wt_session) {
        /* Session accepted: the stream stays open until either side
         * closes it (write_state 3). */
        st->write_state = 3;
        lsquic_stream_wantwrite(stream, 0);
        lsquic_stream_flush(stream);
        return;
    }
#endif
    if (eos) {
        /* NB: the eos argument of lsquic_stream_send_headers is ignored
         * for IETF QUIC, so an empty body must be finished with an
         * explicit shutdown(1) here.  Relying on eos leaves every
         * empty-body response (204s, 304s, HEAD, error statuses) without
         * FIN, which browsers surface as a protocol error — timing- and
         * RTT-dependent because of header-block stashing under low cwnd. */
        lsquic_stream_shutdown(stream, 1);
        st->write_state = 2;
        lsquic_stream_wantread(stream, 1);
        return;
    }
    st->write_state = 1;
    lsquic_stream_wantwrite(stream, 1);
    return;

overflow:
    /* h3_response_header_need() sized the block for every field, so this
     * means a bug in that estimate; never send a truncated header set. */
    CWIST_LOG_ERROR("[HTTP/3] response header block overflow; resetting stream");
fail:
    cwist_free(heap_arr);
    cwist_free(heap_buf);
    lsquic_stream_close(stream);
}

/**
 * @brief on_write callback: serialize the response (HEADERS, then body).
 *
 * Three write states: 0 builds and sends the HEADERS block (status coercion
 * to 500 for invalid values, content-length computed from the actual body,
 * RFC 9114-forbidden connection headers dropped, empty-body responses
 * finished with an explicit shutdown(1) because the sendmsg eos flag is
 * ignored for IETF QUIC); 1 streams the body from memory, pointer, or file
 * (file streaming is chunked a few pread()s per tick so one large response
 * cannot starve the other connections); 2 is done and re-arms reading.
 * Unusable body sources (NULL pointer body / bad fd with non-zero length)
 * reset the stream rather than announce bytes that can never be delivered.
 */
static void h3_sse_on_write(lsquic_stream_t *stream, h3_stream_ctx_t *st) {
    struct cwist_h3_sse_handle *h = st->sse_handle;
    if (!h) {
        lsquic_stream_close(stream);
        return;
    }
    if (st->write_state >= 2) {
        lsquic_stream_wantwrite(stream, 0);
        return;
    }
    if (st->write_state == 0) {
        struct lsxpack_header hdr_arr[4];
        char hbuf[256];
        h3_hdr_out hdrs = {.arr = hdr_arr, .max = 4, .buf = hbuf, .cap = sizeof(hbuf)};
        h3_hdr_out_add_str(&hdrs, ":status", "200");
        h3_hdr_out_add_str(&hdrs, "content-type", "text/event-stream; charset=utf-8");
        h3_hdr_out_add_str(&hdrs, "cache-control", "no-cache");
        h3_hdr_out_add_str(&hdrs, "x-accel-buffering", "no");
        lsquic_http_headers_t headers = {.count = (int)hdrs.count, .headers = hdr_arr};
        int sent = lsquic_stream_send_headers(stream, &headers, h->head_only ? 1 : 0);
        if (sent != 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                lsquic_stream_wantwrite(stream, 1);
                return;
            }
            atomic_store_explicit(&h->dead, 1, memory_order_release);
            h->st = NULL;
            lsquic_stream_close(stream);
            return;
        }
        lsquic_stream_flush(stream);
        if (h->head_only) {
            atomic_store_explicit(&h->dead, 1, memory_order_release);
            h->st = NULL;
            st->write_state = 2;
            lsquic_stream_shutdown(stream, 1);
            lsquic_stream_wantwrite(stream, 0);
            return;
        }
        st->write_state = 1;
    }

    if (st->write_state == 1) {
        pthread_mutex_lock(&h->mu);
        while (h->buf_sent < h->buf_len) {
            ssize_t nw = lsquic_stream_write(stream, h->buf + h->buf_sent, h->buf_len - h->buf_sent);
            if (nw > 0) {
                h->buf_sent += (size_t)nw;
                lsquic_stream_flush(stream);
                continue;
            }
            if (nw == 0 || (nw < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) {
                pthread_mutex_unlock(&h->mu);
                lsquic_stream_wantwrite(stream, 1);
                return;
            }
            atomic_store_explicit(&h->dead, 1, memory_order_release);
            h->st = NULL;
            pthread_mutex_unlock(&h->mu);
            lsquic_stream_close(stream);
            return;
        }
        h->buf_len = 0;
        h->buf_sent = 0;
        bool done = h->eof;
        pthread_mutex_unlock(&h->mu);
        if (done) {
            atomic_store_explicit(&h->dead, 1, memory_order_release);
            h->st = NULL;
            st->write_state = 2;
            lsquic_stream_shutdown(stream, 1);
            lsquic_stream_wantwrite(stream, 0);
        } else {
            lsquic_stream_wantwrite(stream, 0);
        }
    }
}

static void cwist_h3_on_write(lsquic_stream_t *stream, lsquic_stream_ctx_t *st_h) {
    h3_stream_ctx_t *st = (h3_stream_ctx_t *)st_h;
    if (!st || !st->response_ready) return;
    if (st->sse_handle) {
        h3_sse_on_write(stream, st);
        return;
    }
    if (!st->res) {
        /* Response allocation failed upstream; reset instead of dereferencing
         * NULL (which used to take down every stream on the connection). */
        lsquic_stream_close(stream);
        return;
    }

    if (st->write_state == 0) {
        h3_write_response_headers(stream, st);
        return;
    }

    if (st->write_state == 1 && st->res) {
        if (st->res->stream_mode && !h3_materialize_stream_body(st->res)) {
            lsquic_stream_close(stream);
            return;
        }
        bool bodyless = h3_status_forbids_body(st->res->status_code);
        bool is_head = st->req && st->req->method == CWIST_HTTP_HEAD;
        size_t body_len = 0;
        const char *body_data = NULL;

        if (st->res->use_file_stream) {
            /* Fill the congestion window on each callback: loop chunk writes
             * until the stream says EAGAIN instead of one 64 KiB chunk per
             * tick - but cap how many synchronous pread()s a single callback
             * does. This thread also drives lsquic_engine_process_conns()
             * and packet I/O for every other connection; with an unbounded
             * loop, one big response on a wide-open congestion window turns
             * into dozens of blocking pread()s back to back (worse under
             * disk contention/page faults than the SSD-idle case), starving
             * every other connection's ACKs/packets for that whole stretch.
             * Re-arming wantwrite and returning after H3_FILE_CHUNKS_PER_TICK
             * chunks gives the event loop a chance to service other
             * connections between bursts; lsquic calls this back again on
             * the next tick to keep going from where body_sent left off. */
#define H3_FILE_CHUNKS_PER_TICK 4
            int chunks_this_tick = 0;
            while (st->res->file_stream_fd >= 0 && st->body_sent < st->res->file_stream_len) {
                if (chunks_this_tick >= H3_FILE_CHUNKS_PER_TICK) {
                    lsquic_stream_wantwrite(stream, 1);
                    return;
                }
                static __thread char file_buf[65536];
                off_t offset = st->res->file_stream_offset + (off_t)st->body_sent;
                size_t to_read = st->res->file_stream_len - st->body_sent;
                if (to_read > sizeof(file_buf)) to_read = sizeof(file_buf);
                ssize_t nr;
                do {
                    nr = pread(st->res->file_stream_fd, file_buf, to_read, offset);
                } while (nr < 0 && errno == EINTR);
                if (nr > 0) {
                    chunks_this_tick++;
                    ssize_t nw = lsquic_stream_write(stream, file_buf, (size_t)nr);
                    if (nw < 0) {
                        if (errno == EAGAIN || errno == EWOULDBLOCK) {
                            lsquic_stream_wantwrite(stream, 1);
                            return;
                        }
                        lsquic_stream_close(stream);
                        return;
                    }
                    if (nw == 0) {
                        lsquic_stream_wantwrite(stream, 1);
                        return;
                    }
                    st->send_xor ^= h3_xor_bytes((const unsigned char *)file_buf, (size_t)nw);
                    st->body_sent += (size_t)nw;
                    if (nw < nr) {
                        /* Stream buffer full for now; come back when writable. */
                        lsquic_stream_wantwrite(stream, 1);
                        return;
                    }
                    continue;
                } else if (nr == 0) {
                    /* Short EOF (file truncated after fstat): the announced
                     * content-length can no longer be honoured, and finishing
                     * anyway would be a malformed-message error at the
                     * client.  Reset the stream instead. */
                    lsquic_stream_close(stream);
                    return;
                } else {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        /* Retry next tick */
                        lsquic_stream_wantwrite(stream, 1);
                        return;
                    }
                    lsquic_stream_close(stream);
                    return;
                }
            }
#undef H3_FILE_CHUNKS_PER_TICK
            if (st->res->file_stream_fd >= 0) body_len = st->res->file_stream_len;
        } else if (st->res->is_ptr_body) {
            if (!st->res->ptr_body && st->res->ptr_body_len > 0) {
                /* Announced a body we cannot produce; spinning here with
                 * wantwrite armed would hang the stream forever. */
                lsquic_stream_close(stream);
                return;
            }
            body_len = st->res->ptr_body_len;
            body_data = (const char *)st->res->ptr_body;
        } else if (st->res->body) {
            body_len = st->res->body->size;
            body_data = st->res->body->data;
        }

        /* Skip payload writing entirely if body is empty, forbidden, or already fully sent */
        if (bodyless || is_head || body_len == 0 || st->body_sent >= body_len) {
            st->write_state = 2;
            lsquic_stream_shutdown(stream, 1);
            lsquic_stream_wantread(stream, 1);
            return;
        }

        while (body_data && body_len > 0 && st->body_sent < body_len) {
            ssize_t n =
                lsquic_stream_write(stream, body_data + st->body_sent, body_len - st->body_sent);
            if (n > 0) {
                st->send_xor ^=
                    h3_xor_bytes((const unsigned char *)(body_data + st->body_sent), (size_t)n);
                st->body_sent += (size_t)n;
                if (st->body_sent < body_len) {
                    lsquic_stream_wantwrite(stream, 1);
                }
                continue;
            }
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    lsquic_stream_wantwrite(stream, 1);
                    return;
                }
                lsquic_stream_close(stream);
                return;
            }
            /* n == 0: stream buffer full for now; re-arm wantwrite and come back */
            lsquic_stream_wantwrite(stream, 1);
            return;
        }

        if (st->body_sent >= body_len) {
            st->write_state = 2;
            lsquic_stream_shutdown(stream, 1);
            lsquic_stream_wantread(stream, 1);
        } else {
            lsquic_stream_wantwrite(stream, 1);
        }
    }
}

/**
 * @brief on_close callback: destroy the stream ctx and everything it owns
 *        (request, response, body buffer, sequenced-data assembler).
 */
static void cwist_h3_on_close(lsquic_stream_t *stream, lsquic_stream_ctx_t *st_h) {
    h3_stream_ctx_t *st = (h3_stream_ctx_t *)st_h;
    if (st) {
        /* lsquic's WebTransport layer may still read the stream context
         * after on_close (see wt_ctx_guard); never leave it dangling. */
        lsquic_stream_set_ctx(stream, NULL);
#ifdef CWIST_WT_SESSION_API
        if (st->dgc_taken) h3_dgc_detach(stream);
#endif
#ifdef CWIST_WT_STOCK_LSQUIC
        if (st->wt_session) {
            h3_wt_unlink_session(st->wt_session);
            cwist_wt_handle_free(st->wt_session);
        }
        cwist_wt_handle_free(st->wt_stream);
#endif
        if (st->sse_handle) {
            atomic_store_explicit(&st->sse_handle->dead, 1, memory_order_release);
            st->sse_handle->st = NULL;
            cwist_h3_sse_handle_release(st->sse_handle);
            st->sse_handle = NULL;
        }
        if (st->pending) {
            /* A completion still in flight finds the stream gone. */
            st->pending->st = NULL;
            cwist_h3_pending_release(st->pending);
            st->pending = NULL;
        }
        cwist_http_request_destroy(st->req);
        cwist_http_response_destroy(st->res);
        h3_body_release(st); /* also the sequenced-body buffers */
        free(st);
    }
    (void)stream;
}

/**
 * @brief on_dg_write callback: hand the oldest queued datagram to lsquic.
 * @return Bytes copied into @p buf, or 0 when no complete datagram is emitted.
 *
 * Pulls from this connection's own mutex-guarded queue (see h3_conn_ctx_t).
 * An entry that no longer fits the supplied buffer is discarded whole rather
 * than truncated. When the queue drains, the minimum datagram size is reset
 * and want_datagram_write is disarmed so lsquic stops calling back.
 */
static ssize_t cwist_h3_on_dg_write(lsquic_conn_t *conn, void *buf, size_t len) {
    h3_conn_ctx_t *cc = (h3_conn_ctx_t *)lsquic_conn_get_ctx(conn);
    if (!cc) return 0;

    pthread_mutex_lock(&cc->dgram_lock);
    h3_dgram_node_t *n = cc->dgram_head;
    if (!n) {
        pthread_mutex_unlock(&cc->dgram_lock);
        return 0;
    }
    ssize_t written = 0;
    if (n->len <= len) {
        memcpy(buf, n->data, n->len);
        written = (ssize_t)n->len;
    }
    cc->dgram_head = n->next;
    h3_dgram_unaccount_locked(cc, n);
    if (!cc->dgram_head) {
        cc->dgram_tail = NULL;
        lsquic_conn_set_min_datagram_size(conn, 0);
        lsquic_conn_want_datagram_write(conn, 0);
    }
    pthread_mutex_unlock(&cc->dgram_lock);

    free(n);
    return written;
}

/**
 * @brief on_datagram callback: deliver an incoming H3 datagram to the
 *        application's registered datagram callback, if any.
 */
static void cwist_h3_on_datagram(lsquic_conn_t *conn, const void *buf, size_t len) {
    cwist_http3_context *ctx = h3_shared_ctx(conn);
    if (!ctx) return;
    const void *deliver_buf = buf;
    size_t deliver_len = len;
#ifdef CWIST_WT_STOCK_LSQUIC
    /* A WebTransport session's datagram reaches the app without its
     * quarter stream id, as with the session API backend. */
    const void *payload = NULL;
    size_t payload_len = 0;
    if (h3_wt_datagram_payload(conn, buf, len, &payload, &payload_len)) {
        deliver_buf = payload;
        deliver_len = payload_len;
    }
#endif
    if (ctx->datagram_conn_cb) {
        ctx->datagram_conn_cb(conn, deliver_buf, deliver_len, ctx->datagram_conn_user_ctx);
        return;
    }
    if (ctx->datagram_cb) {
        ctx->datagram_cb(deliver_buf, deliver_len, ctx->datagram_user_ctx);
    }
}

#ifdef CWIST_HAVE_LSQUIC_WT
/**
 * @brief on_http_dg_read for a stream that set no HTTP Datagram handler.
 *
 * lsquic calls this for an HTTP Datagram (RFC 9297) whose Quarter Stream ID
 * names an open request stream without one: neither a WebTransport session
 * nor the datagram channel, so an ordinary request (GET, POST, ...) whose
 * method defines no datagram semantics. RFC 9297 section 2 has the receiver
 * abort that stream with H3_DATAGRAM_ERROR. Once the whole request is in
 * (the receive side is done) the datagram is dropped instead (RFC 9297
 * section 2.1).
 */
static void cwist_h3_on_http_dg_read(lsquic_stream_t *stream, lsquic_stream_ctx_t *st_h,
                                     const void *buf, size_t len) {
    (void)buf;
    (void)len;
    h3_stream_ctx_t *st = (h3_stream_ctx_t *)st_h;
    /* Before the header section the method is not known yet: drop (RFC
     * 9297 section 2.1 allows dropping instead of buffering). */
    if (!st || !st->headers_done || st->malformed || st->response_ready || st->pending) return;
    h3_body_release(st);
    st->malformed = 1;
    st->headers_done = 1;
    lsquic_stream_reset(stream, H3_DATAGRAM_ERROR);
}
#endif

#ifdef CWIST_WT_SESSION_API

/**
 * @brief wti_on_session_open callback: accept an extended-CONNECT request as
 *        a WebTransport session.
 * @return Session ctx (a new session-kind cwist_wt_handle_t), or NULL if the
 *         stream ctx is unusable or the handle cannot be allocated.
 *
 * Invokes the application's wt_handler with the request/response pair so it
 * can respond and take over the session.
 */
static lsquic_wt_session_ctx_t *
cwist_h3_wt_on_session_open(void *ctx, lsquic_wt_session_t *sess,
                            const struct lsquic_wt_connect_info *info) {
    (void)info;
    h3_stream_ctx_t *st = (h3_stream_ctx_t *)ctx;
    if (st && st->req && st->res) {
        if (!h3_wt_origin_allowed(st->req->headers)) {
            h3_json_error(st->res, CWIST_HTTP_FORBIDDEN,
                          "{\"error\":\"webtransport origin forbidden\"}");
            return NULL;
        }
        lsquic_conn_t *conn = lsquic_wt_session_conn(sess);
        cwist_http3_context *h3_ctx = h3_shared_ctx(conn);
        cwist_wt_handle_t *session_handle = cwist_wt_handle_new(CWIST_WT_HANDLE_SESSION, sess);
        if (!session_handle) return NULL;
        if (h3_ctx && h3_ctx->wt_handler) {
            const cwist_http_request *outer_req = t_h3_handler_req;
            lsquic_stream_t *outer_stream = t_h3_handler_stream;
            t_h3_handler_req = st->req;
            t_h3_handler_stream = st->stream;
            h3_ctx->wt_handler(st->req, st->res, session_handle);
            t_h3_handler_req = outer_req;
            t_h3_handler_stream = outer_stream;
            if (st->res->status_code < 200 || st->res->status_code >= 300) {
                cwist_wt_handle_free(session_handle);
                return NULL;
            }
        }
        return (lsquic_wt_session_ctx_t *)session_handle;
    }
    return NULL;
}

/**
 * @brief wti_on_session_rejected callback: the peer rejected the session.
 * Intentionally a no-op; rejection details are not surfaced to the app.
 */
static void cwist_h3_wt_on_session_rejected(void *ctx, const struct lsquic_wt_connect_info *info,
                                            unsigned status, const char *reason,
                                            size_t reason_len) {
    (void)ctx;
    (void)info;
    (void)status;
    (void)reason;
    (void)reason_len;
}

/**
 * @brief wti_on_session_close callback: free the session handle (and its
 *        child handles).
 *
 * WebTransport application error codes are 32-bit on the wire. The lsquic
 * WebTransport branch declared these two callbacks with uint64_t when this
 * code was written; the branch head (litespeedtech/lsquic#629) narrows both
 * to uint32_t.
 */
static void cwist_h3_wt_on_session_close(lsquic_wt_session_t *sess,
                                         lsquic_wt_session_ctx_t *sess_ctx, uint32_t code,
                                         const char *reason, size_t reason_len) {
    (void)sess;
    (void)code;
    (void)reason;
    (void)reason_len;
    cwist_wt_handle_free((cwist_wt_handle_t *)sess_ctx);
}

/**
 * @brief Open-callback helper shared by the uni- and bidi-stream callbacks:
 *        wrap the stream in a stream-kind handle and notify the app.
 * @return Stream ctx (a stream-kind handle), or NULL only if handle
 *         allocation fails while a new-stream handler is registered.
 *
 * When no new-stream handler is registered the stream is still wrapped so it
 * stays readable; the app can take it over later.
 */
static lsquic_stream_ctx_t *cwist_h3_wt_on_stream(lsquic_wt_session_t *sess,
                                                  lsquic_stream_t *stream) {
    cwist_http3_context *ctx = NULL;
    if (sess) {
        lsquic_conn_t *conn = lsquic_wt_session_conn(sess);
        if (conn) {
            ctx = h3_shared_ctx(conn);
        }
    }
    cwist_wt_handle_t *stream_handle = cwist_wt_handle_new(CWIST_WT_HANDLE_STREAM, stream);
    if (!stream_handle) return NULL;
    bool is_peer = (lsquic_wt_stream_initiator(stream) == LSQWT_CLIENT);
    bool readable = (lsquic_wt_stream_dir(stream) == LSQWT_BIDI || is_peer);
    if (readable && stream_handle->ptr) {
        lsquic_stream_wantread(stream, 1);
    }
    /* Notify peer-initiated streams immediately. Server-initiated streams
     * (opened via lsquic_wt_open_bidi/uni) are notified in
     * h3_wt_finish_opened_stream() once lsquic_stream_call_on_new() has
     * installed stream->st_ctx. Arm wantread before invoking user code so
     * stream_handle is never dereferenced after the handler may close or
     * free it. */
    if (is_peer && ctx && ctx->wt_new_stream_handler) {
        stream_handle->flags |= CWIST_WT_HANDLE_FLAG_NOTIFIED;
        ctx->wt_new_stream_handler(stream_handle, ctx->wt_new_stream_ctx);
    }
    return (lsquic_stream_ctx_t *)stream_handle;
}

/**
 * @brief wti_on_uni_stream callback: peer opened a unidirectional stream.
 * Delegates to cwist_h3_wt_on_stream().
 */
static lsquic_stream_ctx_t *cwist_h3_wt_on_uni_stream(lsquic_wt_session_t *sess,
                                                      lsquic_stream_t *stream) {
    return cwist_h3_wt_on_stream(sess, stream);
}

/**
 * @brief wti_on_bidi_stream callback: peer opened a bidirectional stream.
 * Delegates to cwist_h3_wt_on_stream().
 */
static lsquic_stream_ctx_t *cwist_h3_wt_on_bidi_stream(lsquic_wt_session_t *sess,
                                                       lsquic_stream_t *stream) {
    return cwist_h3_wt_on_stream(sess, stream);
}

/**
 * @brief wti_on_stream_read callback: first data on a WT stream; notifies
 *        the app's new-stream handler once with the stream handle.
 */
static void cwist_h3_wt_on_stream_read(lsquic_stream_t *stream, lsquic_stream_ctx_t *st_h) {
    cwist_wt_handle_t *stream_handle = (cwist_wt_handle_t *)st_h;
    if (!stream_handle || (stream_handle->flags & CWIST_WT_HANDLE_FLAG_NOTIFIED)) return;
    lsquic_wt_session_t *sess = lsquic_wt_session_from_stream(stream);
    if (!sess) return;
    lsquic_conn_t *conn = lsquic_wt_session_conn(sess);
    cwist_http3_context *ctx = h3_shared_ctx(conn);
    if (ctx && ctx->wt_new_stream_handler) {
        stream_handle->flags |= CWIST_WT_HANDLE_FLAG_NOTIFIED;
        ctx->wt_new_stream_handler(stream_handle, ctx->wt_new_stream_ctx);
    }
}

/**
 * @brief wti_on_stream_write callback: nothing to write from the server
 *        side for WT streams; no-op.
 */
static void cwist_h3_wt_on_stream_write(lsquic_stream_t *stream, lsquic_stream_ctx_t *st_h) {
    (void)stream;
    (void)st_h;
}

/**
 * @brief wti_on_stream_close callback: free the stream handle.
 */
static void cwist_h3_wt_on_stream_close(lsquic_stream_t *stream, lsquic_stream_ctx_t *st_h) {
    /* lsquic's wt_on_close() frees wctx right after returning from this
     * callback without clearing stream->st_ctx; wt_on_stream_committed() may
     * still fire when our FIN is ACKed and dereference the freed wctx. */
    lsquic_stream_set_ctx(stream, NULL);
    cwist_wt_handle_free((cwist_wt_handle_t *)st_h);
}

/**
 * @brief wti_on_stream_ss_code callback: application error code to send when
 *        this stream is reset.  Returns 0 (no specific code).
 */
static uint32_t cwist_h3_wt_on_stream_ss_code(lsquic_stream_t *stream, lsquic_stream_ctx_t *st_h) {
    (void)stream;
    (void)st_h;
    return 0;
}

/**
 * @brief WT datagram-read callback: deliver the payload to the app's
 *        registered datagram callback, if any.
 */
static void cwist_h3_wt_on_datagram_read(lsquic_wt_session_t *sess, const void *buf, size_t len) {
    lsquic_conn_t *conn = lsquic_wt_session_conn(sess);
    cwist_http3_context *ctx = h3_shared_ctx(conn);
    if (ctx && ctx->datagram_cb) {
        ctx->datagram_cb(buf, len, ctx->datagram_user_ctx);
    }
}

/**
 * @brief WT datagram-write callback: nothing queued from the server side;
 *        returns 0 (no datagram to send).
 */
static int cwist_h3_wt_on_datagram_write(lsquic_wt_session_t *sess, size_t max_datagram_size) {
    (void)sess;
    (void)max_datagram_size;
    return 0;
}

static const struct lsquic_webtransport_if cwist_h3_wt_if = {
    .wti_on_session_open = cwist_h3_wt_on_session_open,
    .wti_on_session_rejected = cwist_h3_wt_on_session_rejected,
    .wti_on_session_close = cwist_h3_wt_on_session_close,
    .wti_on_uni_stream = cwist_h3_wt_on_uni_stream,
    .wti_on_bidi_stream = cwist_h3_wt_on_bidi_stream,
    .wti_on_stream_read = cwist_h3_wt_on_stream_read,
    .wti_on_stream_write = cwist_h3_wt_on_stream_write,
    .wti_on_stream_close = cwist_h3_wt_on_stream_close,
    .wti_on_stream_ss_code = cwist_h3_wt_on_stream_ss_code,
    .wti_on_datagram_read = cwist_h3_wt_on_datagram_read,
    .wti_on_datagram_write = cwist_h3_wt_on_datagram_write,
};

#endif /* CWIST_WT_SESSION_API */

static const struct lsquic_stream_if cwist_h3_stream_if = {
    .on_new_conn = cwist_h3_on_new_conn,
    .on_conn_closed = cwist_h3_on_conn_closed,
    .on_conncloseframe_received = cwist_h3_on_conncloseframe_received,
    .on_new_stream = cwist_h3_on_new_stream,
    .on_read = cwist_h3_on_read,
    .on_write = cwist_h3_on_write,
    .on_close = cwist_h3_on_close,
    .on_dg_write = cwist_h3_on_dg_write,
    .on_datagram = cwist_h3_on_datagram,
#ifdef CWIST_HAVE_LSQUIC_WT
    .on_http_dg_read = cwist_h3_on_http_dg_read,
#endif
};

/* ------------------------------------------------------------------ */
/* Context management                                                 */
/* ------------------------------------------------------------------ */

/* --- Shared session ticket key -------------------------------------------
 * Session resumption (and therefore 0-RTT early data) requires the server to
 * issue resumable tickets.  Mirrors the prefork-safe pattern used by the
 * HTTPS stack (src/net/http/https.c): one random key generated at context
 * creation and installed via an explicit ticket-key callback, so tickets
 * issued by one worker resume on any other (SO_REUSEPORT scatters
 * connections across workers).  The key lives for the process lifetime.
 * ------------------------------------------------------------------------- */
typedef struct cwist_h3_ticket_key {
    unsigned char name[16]; /* key_name sent in the ticket */
    unsigned char aes_key[32]; /* AES-256-CBC encryption key  */
    unsigned char hmac_key[32]; /* HMAC-SHA-256 MAC key        */
} cwist_h3_ticket_key;

static int g_h3_ticket_key_ex_data_idx = -1;
static pthread_once_t g_h3_ticket_key_ex_data_once = PTHREAD_ONCE_INIT;

/**
 * @brief pthread_once body: reserve the SSL_CTX ex-data slot that carries
 *        the per-context ticket key.
 */
static void cwist_h3_ticket_key_ex_data_init(void) {
    g_h3_ticket_key_ex_data_idx = SSL_CTX_get_ex_new_index(0, NULL, NULL, NULL, NULL);
}

/**
 * @brief BoringSSL session-ticket key callback (shared ticket-key scheme).
 * @param encrypt Non-zero when producing a new ticket, zero when resuming.
 * @retval 1 Key applied; proceed with the ticket.
 * @retval 0 Decline the ticket (unknown key name, missing key, or crypto
 *         setup failure); a full handshake results.
 *
 * One random key is generated per cwist_http3_context and installed here, so
 * tickets issued by one SO_REUSEPORT worker resume on any other.
 */
static int cwist_h3_ticket_key_cb(SSL *ssl, uint8_t *key_name, uint8_t *iv, EVP_CIPHER_CTX *ectx,
                                  HMAC_CTX *hctx, int encrypt) {
    SSL_CTX *ssl_ctx = ssl ? SSL_get_SSL_CTX(ssl) : NULL;
    const cwist_h3_ticket_key *key = NULL;
    if (ssl_ctx && g_h3_ticket_key_ex_data_idx >= 0) {
        key =
            (const cwist_h3_ticket_key *)SSL_CTX_get_ex_data(ssl_ctx, g_h3_ticket_key_ex_data_idx);
    }
    if (!key) return 0;

    if (encrypt) {
        memcpy(key_name, key->name, sizeof(key->name));
        if (RAND_bytes(iv, 16) != 1) return 0;
        if (EVP_EncryptInit_ex(ectx, EVP_aes_256_cbc(), NULL, key->aes_key, iv) != 1) return 0;
        if (HMAC_Init_ex(hctx, key->hmac_key, sizeof(key->hmac_key), EVP_sha256(), NULL) != 1)
            return 0;
        return 1;
    }

    if (memcmp(key_name, key->name, sizeof(key->name)) != 0) {
        return 0; /* Unknown key: decline the ticket, do a full handshake. */
    }
    if (EVP_DecryptInit_ex(ectx, EVP_aes_256_cbc(), NULL, key->aes_key, iv) != 1) return 0;
    if (HMAC_Init_ex(hctx, key->hmac_key, sizeof(key->hmac_key), EVP_sha256(), NULL) != 1) return 0;
    return 1;
}

/**
 * @brief Arm the server session cache and the shared ticket key so the
 *        context issues resumable tickets (prerequisite for 0-RTT).
 * @param ssl_ctx Context being configured.
 * @param key_io Ticket-key slot owned by the cwist_http3_context wrapper:
 *        when *key_io is NULL a fresh key is generated into it, otherwise the
 *        existing key is installed (a reloaded SSL_CTX keeps issuing and
 *        resuming tickets under the same key). The wrapper frees it.
 */
static void cwist_h3_setup_session_tickets(SSL_CTX *ssl_ctx, cwist_h3_ticket_key **key_io) {
    SSL_CTX_set_session_cache_mode(ssl_ctx, SSL_SESS_CACHE_SERVER);
    SSL_CTX_sess_set_cache_size(ssl_ctx, cwist_tls_sess_cache_size());

    pthread_once(&g_h3_ticket_key_ex_data_once, cwist_h3_ticket_key_ex_data_init);
    if (g_h3_ticket_key_ex_data_idx < 0) return;

    if (!*key_io) {
        cwist_h3_ticket_key *key = (cwist_h3_ticket_key *)cwist_alloc(sizeof(*key));
        if (!key) return;
        if (RAND_bytes((uint8_t *)key, sizeof(*key)) != 1) {
            cwist_free(key);
            return; /* Fall back to the library-internal (per-worker) keys. */
        }
        cwist_gc_scope_disown(key);
        *key_io = key;
    }
    SSL_CTX_set_ex_data(ssl_ctx, g_h3_ticket_key_ex_data_idx, *key_io);
    SSL_CTX_set_tlsext_ticket_key_cb(ssl_ctx, cwist_h3_ticket_key_cb);
}

/**
 * @brief Apply the common server-side SSL_CTX configuration.
 * @param early_data Non-zero to enable TLS 1.3 early data (0-RTT).
 * @param key_io Shared session-ticket key slot (see
 *        cwist_h3_setup_session_tickets()).
 * @return Always 0.  QUIC transport parameters are supplied by lsquic, not
 *         here.
 *
 * Pins TLS 1.3, installs default verify paths, the ALPN selection callback,
 * and the shared session-ticket key machinery.
 */
/* Record the negotiated key-exchange group on the connection's context once
 * the handshake completes (lsquic exposes no SSL accessor for its conns). */
/* Also tracks early data for the 0-RTT replay guard (see h3_early_note()):
 * a connection is early from the moment its SSL accepts early data until
 * SSL_CB_HANDSHAKE_DONE, which BoringSSL raises once the client Finished has
 * been processed. */
static void cwist_h3_tls_info_cb(const SSL *ssl, int where, int ret) {
    (void)ret;
    lsquic_conn_t *conn = lsquic_ssl_to_conn(ssl);
    if (!conn) return;
    if (where & SSL_CB_HANDSHAKE_DONE) {
        h3_conn_ctx_t *cc = (h3_conn_ctx_t *)lsquic_conn_get_ctx(conn);
        if (cc) {
            h3_early_forget((SSL *)ssl, false);
            cc->tls_group = SSL_get_group_id(ssl);
            cc->tls_early = 0;
            cc->tls_done = 1;
        } else {
            /* Keep any already-parked early-data entry until
             * h3_early_claim() transfers it to the new conn ctx; record that
             * the handshake finished so post-handshake streams do not stay
             * stuck in early state. Only mark H3_EARLY_DONE when no entry is
             * parked and SSL_in_early_data() is still set. */
            pthread_once(&g_h3_early_once, h3_early_ex_init);
            if (g_h3_early_ex_idx >= 0) {
                void *v = SSL_get_ex_data(ssl, g_h3_early_ex_idx);
                if (v && v != H3_EARLY_DONE) {
                    h3_early_ssl_t *e = (h3_early_ssl_t *)v;
                    int group = SSL_get_group_id(ssl);
                    pthread_mutex_lock(&g_h3_early_lock);
                    e->done = 1;
                    e->tls_group = group;
                    pthread_mutex_unlock(&g_h3_early_lock);
                } else if (!v && SSL_in_early_data(ssl)) {
                    if (SSL_set_ex_data((SSL *)ssl, g_h3_early_ex_idx, H3_EARLY_DONE) != 1) {
                        h3_early_note_fail(conn);
                    }
                }
            }
        }
        return;
    }
    if (SSL_in_early_data(ssl)) h3_early_note((SSL *)ssl, conn);
}

static int cwist_h3_ssl_ctx_init(SSL_CTX *ssl_ctx, int early_data, cwist_h3_ticket_key **key_io) {
    SSL_CTX_set_info_callback(ssl_ctx, cwist_h3_tls_info_cb);
    SSL_CTX_set_min_proto_version(ssl_ctx, TLS1_3_VERSION);
    SSL_CTX_set_max_proto_version(ssl_ctx, TLS1_3_VERSION);
    SSL_CTX_set_default_verify_paths(ssl_ctx);
    SSL_CTX_set_alpn_select_cb(ssl_ctx, cwist_h3_alpn_select_cb, NULL);
    cwist_h3_setup_session_tickets(ssl_ctx, key_io);

    if (early_data) {
        SSL_CTX_set_early_data_enabled(ssl_ctx, 1);
    }

    /* Server-side QUIC transport parameters will be supplied by lsquic */
    return 0;
}

/**
 * @brief Scrub and free a session-ticket key allocated by
 *        cwist_h3_setup_session_tickets().
 */
static void cwist_h3_free_ticket_key(cwist_h3_ticket_key *key) {
    if (key) {
        OPENSSL_cleanse(key, sizeof(*key));
        cwist_free(key);
    }
}

/**
 * @brief Build a fully configured HTTP/3 server SSL_CTX from PEM files.
 * @param out Receives the new SSL_CTX (caller owns the reference).
 * @param cert_path PEM file with the certificate chain.
 * @param key_path PEM file with the private key.
 * @param early_data Non-zero to enable TLS 1.3 early data.
 * @param key_io Shared session-ticket key slot (generated when NULL).
 * @return err.error.err_i16 == 0 on success.
 *
 * Shared by cwist_http3_init_context() and cwist_http3_reload_context().
 */
static cwist_error_t cwist_h3_build_ssl_ctx(SSL_CTX **out, const char *cert_path,
                                            const char *key_path, int early_data,
                                            cwist_h3_ticket_key **key_io) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);

    const SSL_METHOD *method = TLS_method();
    SSL_CTX *ssl_ctx = SSL_CTX_new(method);
    if (!ssl_ctx) {
        err.error.err_i16 = -1;
        return err;
    }

    cwist_h3_ssl_ctx_init(ssl_ctx, early_data, key_io);

    if (SSL_CTX_use_certificate_chain_file(ssl_ctx, cert_path) <= 0 ||
        SSL_CTX_use_PrivateKey_file(ssl_ctx, key_path, SSL_FILETYPE_PEM) <= 0) {
        SSL_CTX_free(ssl_ctx);
        err.error.err_i16 = -1;
        return err;
    }

    if (cwist_tls_autoload_intermediates(ssl_ctx) < 0) {
        SSL_CTX_free(ssl_ctx);
        err.error.err_i16 = -1;
        return err;
    }

    if (SSL_CTX_check_private_key(ssl_ctx) != 1) {
        SSL_CTX_free(ssl_ctx);
        err.error.err_i16 = -1;
        return err;
    }

    *out = ssl_ctx;
    err.error.err_i16 = 0;
    return err;
}

/**
 * @brief Create an HTTP/3 server context from a certificate/key pair.
 * @param ctx Receives the new context.
 * @param cert_path PEM file with the certificate chain.
 * @param key_path PEM file with the private key.
 * @return err.error.err_i16 == 0 on success; -1 on bad arguments, TLS setup
 *         failure, or OOM.  On failure all partial state is unwound and
 *         *ctx is untouched.
 *
 * Takes a process-wide lsquic reference (released by
 * cwist_http3_destroy_context()).
 */
cwist_error_t cwist_http3_init_context(cwist_http3_context **ctx, const char *cert_path,
                                       const char *key_path) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!ctx || !cert_path || !key_path) {
        err.error.err_i16 = -1;
        return err;
    }

    cwist_h3_global_acquire();

    cwist_h3_ticket_key *tkey = NULL;
    SSL_CTX *ssl_ctx = NULL;
    err = cwist_h3_build_ssl_ctx(&ssl_ctx, cert_path, key_path, 0, &tkey);
    if (!cwist_error_is_ok(&err)) {
        cwist_h3_free_ticket_key(tkey);
        cwist_h3_global_release();
        return err;
    }

    *ctx = (cwist_http3_context *)cwist_alloc(sizeof(cwist_http3_context));
    if (!*ctx) {
        SSL_CTX_free(ssl_ctx);
        cwist_h3_free_ticket_key(tkey);
        cwist_h3_global_release();
        err.error.err_i16 = -1;
        return err;
    }

    cwist_gc_scope_disown(*ctx);
    memset(*ctx, 0, sizeof(cwist_http3_context));
    (*ctx)->ssl_ctx = ssl_ctx;
    (*ctx)->udp_fd = -1;
    (*ctx)->allow_migration = 1; /* on unless the application turns it off */
    (*ctx)->ticket_key = tkey;
    pthread_rwlock_init(&(*ctx)->ssl_ctx_lock, NULL);
    err.error.err_i16 = 0;
    return err;
}

/**
 * @brief Create an HTTP/3 server context with an ephemeral self-signed
 *        certificate ("localhost", RSA-2048, 1-year validity).
 * @param ctx Receives the new context.
 * @return err.error.err_i16 == 0 on success; -1 on TLS setup failure or OOM.
 *         On failure all partial state is unwound.
 *
 * Intended for tests and local deployments where provisioning a real
 * certificate is impractical.  Takes a process-wide lsquic reference
 * (released by cwist_http3_destroy_context()).
 */
cwist_error_t cwist_http3_init_context_ephemeral(cwist_http3_context **ctx) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!ctx) {
        err.error.err_i16 = -1;
        return err;
    }

    cwist_h3_global_acquire();

    cwist_h3_ticket_key *tkey = NULL;
    const SSL_METHOD *method = TLS_method();
    SSL_CTX *ssl_ctx = SSL_CTX_new(method);
    if (!ssl_ctx) {
        cwist_h3_global_release();
        err.error.err_i16 = -1;
        return err;
    }

    cwist_h3_ssl_ctx_init(ssl_ctx, 0, &tkey);

    EVP_PKEY_CTX *pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, NULL);
    if (!pctx) {
        cwist_h3_free_ticket_key(tkey);
        SSL_CTX_free(ssl_ctx);
        cwist_h3_global_release();
        err.error.err_i16 = -1;
        return err;
    }
    if (EVP_PKEY_keygen_init(pctx) <= 0 || EVP_PKEY_CTX_set_rsa_keygen_bits(pctx, 2048) <= 0) {
        EVP_PKEY_CTX_free(pctx);
        cwist_h3_free_ticket_key(tkey);
        SSL_CTX_free(ssl_ctx);
        cwist_h3_global_release();
        err.error.err_i16 = -1;
        return err;
    }
    EVP_PKEY *pkey = NULL;
    if (EVP_PKEY_keygen(pctx, &pkey) <= 0 || !pkey) {
        EVP_PKEY_CTX_free(pctx);
        cwist_h3_free_ticket_key(tkey);
        SSL_CTX_free(ssl_ctx);
        cwist_h3_global_release();
        err.error.err_i16 = -1;
        return err;
    }
    EVP_PKEY_CTX_free(pctx);

    X509 *x509 = X509_new();
    if (!x509) {
        EVP_PKEY_free(pkey);
        cwist_h3_free_ticket_key(tkey);
        SSL_CTX_free(ssl_ctx);
        cwist_h3_global_release();
        err.error.err_i16 = -1;
        return err;
    }
    ASN1_INTEGER_set(X509_get_serialNumber(x509), 1);
    X509_gmtime_adj(X509_get_notBefore(x509), 0);
    X509_gmtime_adj(X509_get_notAfter(x509), 31536000L);
    X509_set_pubkey(x509, pkey);

    /* Self-signed subject */
    X509_NAME *subj = X509_get_subject_name(x509);
    X509_NAME_add_entry_by_txt(subj, "CN", MBSTRING_ASC, (const unsigned char *)"localhost", -1, -1,
                               0);
    X509_set_issuer_name(x509, subj);
    X509_sign(x509, pkey, EVP_sha256());

    if (SSL_CTX_use_certificate(ssl_ctx, x509) != 1 || SSL_CTX_use_PrivateKey(ssl_ctx, pkey) != 1) {
        X509_free(x509);
        EVP_PKEY_free(pkey);
        cwist_h3_free_ticket_key(tkey);
        SSL_CTX_free(ssl_ctx);
        cwist_h3_global_release();
        err.error.err_i16 = -1;
        return err;
    }

    X509_free(x509);
    EVP_PKEY_free(pkey);

    *ctx = (cwist_http3_context *)cwist_alloc(sizeof(cwist_http3_context));
    if (!*ctx) {
        cwist_h3_free_ticket_key(tkey);
        SSL_CTX_free(ssl_ctx);
        cwist_h3_global_release();
        err.error.err_i16 = -1;
        return err;
    }

    cwist_gc_scope_disown(*ctx);
    memset(*ctx, 0, sizeof(cwist_http3_context));
    (*ctx)->ssl_ctx = ssl_ctx;
    (*ctx)->udp_fd = -1;
    (*ctx)->allow_migration = 1; /* on unless the application turns it off */
    (*ctx)->ticket_key = tkey;
    pthread_rwlock_init(&(*ctx)->ssl_ctx_lock, NULL);
    err.error.err_i16 = 0;
    return err;
}

/**
 * @brief Graceful shutdown: send GOAWAY on every live connection (and stop
 *        accepting new ones), then give the engine one chance to flush the
 *        queued packets before teardown.
 *
 * lsquic_engine_cooldown() marks full connections going away (GOAWAY per
 * RFC 9114 Section 5.2); the ensuing lsquic_engine_destroy() closes them with
 * CONNECTION_CLOSE/H3_NO_ERROR instead of leaving clients hanging on
 * silence.  No-op when the engine was never created.
 */
static void cwist_h3_engine_graceful_stop(cwist_http3_context *ctx) {
    lsquic_engine_t *engine = (lsquic_engine_t *)ctx->engine;
    if (!engine) return;
    lsquic_engine_cooldown(engine);
    lsquic_engine_process_conns(engine);
    if (ctx->udp_fd >= 0 && lsquic_engine_has_unsent_packets(engine)) {
        lsquic_engine_send_unsent_packets(engine);
    }
}

/**
 * @brief Destroy a context: graceful engine stop, engine destroy, hset
 *        sweep, SSL_CTX and ticket-key teardown, context free.
 * @param ctx Context from cwist_http3_init_context*(); may be NULL (no-op).
 *
 * Releases the process-wide lsquic reference taken at init.  Must not be
 * called concurrently with cwist_http3_server_loop() on the same context.
 */
void cwist_http3_destroy_context(cwist_http3_context *ctx) {
    if (ctx) {
        if (ctx->engine) {
            cwist_h3_engine_graceful_stop(ctx);
            lsquic_engine_destroy((lsquic_engine_t *)ctx->engine);
            ctx->engine = NULL;
        }
        cwist_h3_hset_sweep(ctx);
        if (ctx->ssl_ctx) {
            SSL_CTX_free(ctx->ssl_ctx);
            ctx->ssl_ctx = NULL;
        }
        if (ctx->ssl_ctx_handout) {
            SSL_CTX_free(ctx->ssl_ctx_handout);
            ctx->ssl_ctx_handout = NULL;
        }
        pthread_rwlock_destroy(&ctx->ssl_ctx_lock);
        /* The shared ticket key outlives every SSL_CTX it was installed on:
         * retired reload predecessors die with their last connection, all
         * closed by the engine destroy above. */
        cwist_h3_free_ticket_key((cwist_h3_ticket_key *)ctx->ticket_key);
        ctx->ticket_key = NULL;
        cwist_free(ctx->tls_groups);
        cwist_free(ctx);
        cwist_h3_global_release();
    }
}

int cwist_http3_internal_set_tls_groups(cwist_http3_context *ctx, const char *groups) {
    if (!ctx || !groups) return -1;
    char *copy = cwist_strdup(groups);
    if (!copy) return -1;
    pthread_rwlock_wrlock(&ctx->ssl_ctx_lock);
    int ok = ctx->ssl_ctx && SSL_CTX_set1_groups_list(ctx->ssl_ctx, groups) == 1;
    if (ok) {
        cwist_free(ctx->tls_groups);
        ctx->tls_groups = copy;
    }
    pthread_rwlock_unlock(&ctx->ssl_ctx_lock);
    if (!ok) cwist_free(copy);
    return ok ? 0 : -1;
}

/**
 * @brief Swap in a new certificate chain and key without dropping QUIC
 *        connections. See the public contract in http3.h.
 */
cwist_error_t cwist_http3_reload_context(cwist_http3_context *ctx, const char *cert_path,
                                         const char *key_path) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!ctx || !cert_path || !key_path) {
        err.error.err_i16 = -1;
        return err;
    }

    int early_data = 0;
    char *tls_groups = NULL;
    cwist_h3_ticket_key *existing_tkey = NULL;
    pthread_rwlock_rdlock(&ctx->ssl_ctx_lock);
    early_data = __atomic_load_n(&ctx->early_data_enabled, __ATOMIC_ACQUIRE);
    existing_tkey = (cwist_h3_ticket_key *)ctx->ticket_key;
    if (ctx->tls_groups) {
        tls_groups = cwist_strdup(ctx->tls_groups);
        if (!tls_groups) {
            pthread_rwlock_unlock(&ctx->ssl_ctx_lock);
            err.error.err_i16 = -1;
            return err;
        }
    }
    pthread_rwlock_unlock(&ctx->ssl_ctx_lock);

    /* The wrapper owns the shared ticket key; the new SSL_CTX reuses it, so
     * tickets issued before the reload still resume afterwards. */
    SSL_CTX *new_ctx = NULL;
    cwist_h3_ticket_key *tkey = existing_tkey;
    err = cwist_h3_build_ssl_ctx(&new_ctx, cert_path, key_path, early_data, &tkey);
    if (!cwist_error_is_ok(&err)) {
        if (tkey != existing_tkey) cwist_h3_free_ticket_key(tkey);
        cwist_free(tls_groups);
        return err;
    }
    /* Key-exchange policy (PQC layer) survives the certificate swap. */
    if (tls_groups && SSL_CTX_set1_groups_list(new_ctx, tls_groups) != 1) {
        SSL_CTX_free(new_ctx);
        if (tkey != existing_tkey) cwist_h3_free_ticket_key(tkey);
        cwist_free(tls_groups);
        err.error.err_i16 = -1;
        return err;
    }

    pthread_rwlock_wrlock(&ctx->ssl_ctx_lock);
    if (tkey != existing_tkey) {
        if (!ctx->ticket_key) {
            ctx->ticket_key = tkey;
        } else {
            /* Another concurrent reload initialized ctx->ticket_key first. */
            if (g_h3_ticket_key_ex_data_idx >= 0) {
                SSL_CTX_set_ex_data(new_ctx, g_h3_ticket_key_ex_data_idx, ctx->ticket_key);
            }
            cwist_h3_free_ticket_key(tkey);
        }
    }
    int cur_early_data = __atomic_load_n(&ctx->early_data_enabled, __ATOMIC_ACQUIRE);
    if (cur_early_data != early_data) {
        SSL_CTX_set_early_data_enabled(new_ctx, cur_early_data ? 1 : 0);
    }
    if (ctx->tls_groups && (!tls_groups || strcmp(ctx->tls_groups, tls_groups) != 0)) {
        if (SSL_CTX_set1_groups_list(new_ctx, ctx->tls_groups) != 1) {
            pthread_rwlock_unlock(&ctx->ssl_ctx_lock);
            SSL_CTX_free(new_ctx);
            cwist_free(tls_groups);
            err.error.err_i16 = -1;
            return err;
        }
    }
    SSL_CTX *old_ctx = ctx->ssl_ctx;
    ctx->ssl_ctx = new_ctx;
    pthread_rwlock_unlock(&ctx->ssl_ctx_lock);

    cwist_free(tls_groups);

    /* Drops only the listener's reference; the handout pin and live
     * connections hold their own. */
    if (old_ctx) SSL_CTX_free(old_ctx);

    err.error.err_i16 = 0;
    return err;
}

/**
 * @brief Return the last CONNECTION_CLOSE received from a peer.
 * @param app_error_out Receives whether the close carried an application
 *                      error (may be NULL).
 * @param code_out Receives the error code (may be NULL).
 * @param reason_buf Receives the NUL-terminated reason text, truncated to
 *                   fit (may be NULL).
 * @param buf_len Capacity of @p reason_buf.
 * @retval 0 A close frame has been recorded and the outputs were filled.
 * @retval -1 No CONNECTION_CLOSE has been received (or @p ctx is NULL).
 *
 * The engine thread publishes the fields with a release store of
 * last_close_received, which this reads with acquire. A later close frame
 * rewrites them, so read them once the serve loop has stopped.
 */
int cwist_http3_last_close_error(const cwist_http3_context *ctx, bool *app_error_out,
                                 uint64_t *code_out, char *reason_buf, size_t buf_len) {
    if (!ctx || !__atomic_load_n(&ctx->last_close_received, __ATOMIC_ACQUIRE)) return -1;
    if (app_error_out) *app_error_out = ctx->last_close_app_error == 1;
    if (code_out) *code_out = ctx->last_close_code;
    if (reason_buf && buf_len > 0) {
        size_t n = strlen(ctx->last_close_reason);
        if (n >= buf_len) n = buf_len - 1;
        memcpy(reason_buf, ctx->last_close_reason, n);
        reason_buf[n] = '\0';
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Server loop                                                        */
/* ------------------------------------------------------------------ */

static uint16_t h3_local_port(const struct sockaddr_storage *local_addr, socklen_t local_addr_len) {
    if (!local_addr) return 0;
    if (local_addr->ss_family == AF_INET && local_addr_len >= sizeof(struct sockaddr_in)) {
        return ((const struct sockaddr_in *)local_addr)->sin_port;
    }
    if (local_addr->ss_family == AF_INET6 && local_addr_len >= sizeof(struct sockaddr_in6)) {
        return ((const struct sockaddr_in6 *)local_addr)->sin6_port;
    }
    return 0;
}

static void cwist_h3_normalize_packet_addrs(struct sockaddr_storage *local, socklen_t *local_len,
                                            struct sockaddr_storage *peer) {
    if (peer->ss_family == AF_INET6) {
        const struct sockaddr_in6 *peer6 = (const struct sockaddr_in6 *)peer;
        if (IN6_IS_ADDR_V4MAPPED(&peer6->sin6_addr)) {
            struct sockaddr_in peer4 = {.sin_family = AF_INET, .sin_port = peer6->sin6_port};
            memcpy(&peer4.sin_addr, (const unsigned char *)&peer6->sin6_addr + 12,
                   sizeof(peer4.sin_addr));
            memset(peer, 0, sizeof(*peer));
            memcpy(peer, &peer4, sizeof(peer4));
        }
    }

    if (local && local_len && *local_len && peer->ss_family == AF_INET &&
        local->ss_family == AF_INET6) {
        const struct sockaddr_in6 *local6 = (const struct sockaddr_in6 *)local;
        if (IN6_IS_ADDR_UNSPECIFIED(&local6->sin6_addr) ||
            IN6_IS_ADDR_V4MAPPED(&local6->sin6_addr)) {
            struct sockaddr_in local4 = {.sin_family = AF_INET, .sin_port = local6->sin6_port};
            if (IN6_IS_ADDR_V4MAPPED(&local6->sin6_addr)) {
                memcpy(&local4.sin_addr, (const unsigned char *)&local6->sin6_addr + 12,
                       sizeof(local4.sin_addr));
            }
            memset(local, 0, sizeof(*local));
            memcpy(local, &local4, sizeof(local4));
            *local_len = sizeof(local4);
        }
    }
}

/* lsquic's largest accepted es_idle_timeout (lsquic_engine_check_settings). */
#define H3_MAX_IDLE_TIMEOUT_S 600u

/* Milliseconds (> 0) to whole seconds, rounded up. */
static unsigned h3_ms_to_secs_ceil(int ms) {
    return (unsigned)(((long long)ms + 999) / 1000);
}

/**
 * @brief Fill @p settings with the lsquic server engine settings for @p ctx
 *        (internal; see http3_global.h).
 */
void cwist_http3_internal_engine_settings(const cwist_http3_context *ctx,
                                          struct lsquic_engine_settings *settings) {
    lsquic_engine_init_settings(settings, LSENG_HTTP_SERVER);
    settings->es_support_push = ctx->push_enabled;
    /* Contexts start with allow_migration = 1 (init functions); an
     * explicit 0 now turns migration off instead of being ignored. */
    settings->es_allow_migration = ctx->allow_migration ? 1 : 0;
    settings->es_max_delayed_0rtt_packets = 32;
    /* A client needs three unidirectional streams (control, QPACK encoder
     * and decoder); RFC 9114 Section 6.2 asks for at least that. A larger
     * limit lets conformance tools open extra streams to check how the
     * server rejects them. */
    {
        const char *uni = getenv("CWIST_H3_MAX_UNI_STREAMS");
        char *end = NULL;
        unsigned long n = uni ? strtoul(uni, &end, 10) : 0;
        if (uni && end && *end == '\0' && n >= 3 && n <= 100)
            settings->es_init_max_streams_uni = (unsigned)n;
    }
    settings->es_datagrams = ctx->datagram_enabled;
#ifdef CWIST_WT_STOCK_LSQUIC
    if (ctx->wt_handler) {
        /* Stock lsquic sends SETTINGS_ENABLE_WEBTRANSPORT, the session limit,
         * H3_DATAGRAM and SETTINGS_ENABLE_CONNECT_PROTOCOL when this is on;
         * the DATAGRAM transport parameter needs es_datagrams. */
        settings->es_webtransport_server = 1;
        settings->es_max_webtransport_server_streams = 1;
        settings->es_datagrams = 1;
    }
#elif defined(CWIST_WT_SESSION_API)
    if (ctx->wt_handler) {
        /* Required lsquic settings for WebTransport (see DEV_LSQUIC.md).
         * RFC 9297 Section 3.1: H3_DATAGRAM is only meaningful when the
         * QUIC DATAGRAM transport parameter is also sent, so enabling
         * WebTransport (or H3 datagrams) must force es_datagrams on. */
        settings->es_webtransport = 1;
        settings->es_http_datagrams = 1;
        settings->es_datagrams = 1;
        settings->es_max_webtransport_sessions = 1;
        settings->es_reset_stream_at = 1;
    }
    /* Without a WebTransport handler H3_DATAGRAM stays off: nothing on this
     * server could consume HTTP Datagrams, and advertising it would turn
     * every DATAGRAM frame on the connection into one (RFC 9297 Section
     * 2.1), so raw RFC 9221 datagrams from a client that also offers
     * H3_DATAGRAM would be misread. */
#endif
    /* RFC 9114 section 4.2.2: tell clients the limit up front. A larger
     * section is still answered 431 on its own stream. */
    settings->es_max_header_list_size = H3_MAX_FIELD_SECTION_SIZE;
    settings->es_max_cfcw = 16 * 1024 * 1024;
    settings->es_max_sfcw = 8 * 1024 * 1024;
    settings->es_init_max_data = 16 * 1024 * 1024;
    settings->es_init_max_stream_data_bidi_remote = 8 * 1024 * 1024;
    settings->es_init_max_stream_data_bidi_local = 8 * 1024 * 1024;
    settings->es_init_max_stream_data_uni = 8 * 1024 * 1024;
    settings->es_init_max_streams_bidi = 256;
    settings->es_ecn = 1;
    settings->es_pace_packets = 1;
    settings->es_optimistic_nat = 1;

    /* lsquic takes these in whole seconds, where 0 means "none": round up
     * so a sub-second value never turns into "no idle timeout" or "no
     * ping". lsquic rejects an idle timeout over 600 s (the engine would
     * not start), so cap it there. <= 0 keeps lsquic's default. */
    if (ctx->idle_timeout_ms > 0) {
        unsigned secs = h3_ms_to_secs_ceil(ctx->idle_timeout_ms);
        settings->es_idle_timeout = secs > H3_MAX_IDLE_TIMEOUT_S ? H3_MAX_IDLE_TIMEOUT_S : secs;
    }
    if (ctx->handshake_timeout_ms > 0)
        settings->es_handshake_to = (unsigned long)ctx->handshake_timeout_ms * 1000UL;
    if (ctx->ping_period_ms > 0) settings->es_ping_period = h3_ms_to_secs_ceil(ctx->ping_period_ms);
    if (ctx->noprogress_timeout_ms > 0)
        settings->es_noprogress_timeout = h3_ms_to_secs_ceil(ctx->noprogress_timeout_ms);
}

/**
 * @brief Run the blocking HTTP/3 server loop on a UDP socket.
 * @param udp_fd Bound UDP socket; forced non-blocking here (idempotent).
 * @param ctx Context with an initialized SSL_CTX.
 * @param handler Request handler invoked per request (required).
 * @param user_ctx Passed through to @p handler.
 * @return err.error.err_i16 == 0 when the loop exits cleanly (ctx->running
 *         cleared or process shutdown); -1 on invalid arguments or setup
 *         failure (socket flags, epoll, memory).
 *
 * Configures lsquic engine settings from the context's knobs (push,
 * WebTransport, datagrams, flow-control windows, timeout set), then polls
 * the socket (epoll on Linux, poll elsewhere; recvmmsg batching when
 * available), feeds packets to the engine, and processes connections until
 * shutdown.  Linux receive batches and the packet buffer are heap-allocated
 * so the loop does not require an oversized thread stack.  On exit the
 * engine is gracefully stopped and destroyed.  CWIST_H3_DEBUG=1 routes
 * lsquic's logger to stderr.
 */
cwist_error_t cwist_http3_server_loop(int udp_fd, cwist_http3_context *ctx,
                                      cwist_http3_request_handler_func handler, void *user_ctx) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (udp_fd < 0 || !ctx || !ctx->ssl_ctx || !handler) {
        err.error.err_i16 = -1;
        return err;
    }

    struct lsquic_engine_settings settings;
    cwist_http3_internal_engine_settings(ctx, &settings);

    char err_buf[256];
    if (lsquic_engine_check_settings(&settings, LSENG_HTTP_SERVER, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "[HTTP/3] Invalid engine settings: %s\n", err_buf);
        err.error.err_i16 = -1;
        return err;
    }

    /* ea_packets_out_ctx points at ctx->udp_fd (not the udp_fd local) so the
     * pointer stays valid for the graceful-shutdown flush in
     * cwist_http3_destroy_context(), which may run after this function's
     * frame is gone. */
    ctx->udp_fd = udp_fd;

    struct lsquic_engine_api api = {
        .ea_stream_if = &cwist_h3_stream_if,
        .ea_stream_if_ctx = ctx,
        .ea_packets_out = cwist_h3_packets_out,
        .ea_packets_out_ctx = &ctx->udp_fd,
        .ea_get_ssl_ctx = cwist_h3_get_ssl_ctx,
        .ea_hsi_if = &cwist_h3_hset_if,
        .ea_hsi_ctx = ctx,
        .ea_settings = &settings,
        .ea_alpn = "h3",
    };

    lsquic_engine_t *engine = lsquic_engine_new(LSENG_HTTP_SERVER, &api);
    if (!engine) {
        err.error.err_i16 = -1;
        return err;
    }

    /* Diagnostic hook: CWIST_H3_DEBUG=1 routes lsquic's internal logger to
     * stderr so CONNECTION_CLOSE error codes become visible in the journal.
     * The last received close frame is also recorded on the context for
     * programmatic access via cwist_http3_last_close_error(). */
    if (getenv("CWIST_H3_DEBUG")) {
        static const struct lsquic_logger_if h3_log_if = {
            .log_buf = cwist_h3_log_stderr,
        };
        lsquic_logger_init(&h3_log_if, NULL, LLTS_HHMMSSMS);
        lsquic_logger_lopt("engine=debug,conn=debug,event=debug");
    }

    ctx->engine = engine;
    ctx->handler = handler;
    ctx->user_ctx = user_ctx;
    __atomic_store_n(&ctx->running, 1, __ATOMIC_RELEASE);

    /* The receive loop relies on MSG_DONTWAIT, which some platforms lack
     * (it degrades to 0).  Guarantee non-blocking semantics at the socket
     * level instead; idempotent if the caller already set O_NONBLOCK. */
    int fl = fcntl(udp_fd, F_GETFL, 0);
    if (fl >= 0 && !(fl & O_NONBLOCK)) {
        fcntl(udp_fd, F_SETFL, fl | O_NONBLOCK);
    }

    struct sockaddr_storage local_addr;
    socklen_t local_addr_len = sizeof(local_addr);
    if (getsockname(udp_fd, (struct sockaddr *)&local_addr, &local_addr_len) != 0) {
        local_addr_len = 0;
    }

#ifdef IP_PKTINFO
    int opt_pktinfo = 1;
    setsockopt(udp_fd, IPPROTO_IP, IP_PKTINFO, &opt_pktinfo, sizeof(opt_pktinfo));
#endif
#ifdef IP_RECVTOS
    int opt_tos = 1;
    setsockopt(udp_fd, IPPROTO_IP, IP_RECVTOS, &opt_tos, sizeof(opt_tos));
#endif
#ifdef IPV6_RECVPKTINFO
    int opt_pktinfo6 = 1;
    setsockopt(udp_fd, IPPROTO_IPV6, IPV6_RECVPKTINFO, &opt_pktinfo6, sizeof(opt_pktinfo6));
#endif
#ifdef IPV6_RECVTCLASS
    int opt_tclass = 1;
    setsockopt(udp_fd, IPPROTO_IPV6, IPV6_RECVTCLASS, &opt_tclass, sizeof(opt_tclass));
#endif

    unsigned char *pkt_buf = malloc(65535);
    if (!pkt_buf) {
        lsquic_engine_destroy(engine);
        ctx->engine = NULL;
        err.error.err_i16 = -1;
        return err;
    }

#ifdef __linux__
    int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd < 0) {
        free(pkt_buf);
        err.error.err_i16 = -1;
        lsquic_engine_destroy(engine);
        ctx->engine = NULL;
        return err;
    }
    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.fd = udp_fd;
    if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, udp_fd, &ev) < 0) {
        free(pkt_buf);
        close(epoll_fd);
        err.error.err_i16 = -1;
        lsquic_engine_destroy(engine);
        ctx->engine = NULL;
        return err;
    }
#endif

#if defined(__linux__) && defined(_GNU_SOURCE)
#define H3_RECV_BATCH 32
    /* recvmmsg() batch scratch space: was 5 fixed-size arrays declared on
     * the stack inside the loop below (2.1MB total, dominated by
     * batch_bufs[32][65535]). That only worked because this loop is known
     * to run on a dedicated thread with the default ~8MB stack - the
     * comment used to live right above the arrays explaining that TLS
     * (.tbss) had been tried and rejected for the same reason (it forces
     * every explicit pthread stack size below ~2.2MB to fail). Heap
     * allocation removes that "must have a big-stack thread" requirement
     * entirely without reintroducing the TLS problem (this was never
     * about a thread-local instance, just about not using the stack),
     * paying one extra pointer indirection per packet in exchange. Sized
     * once here, freed once after the loop below (same place pkt_buf is),
     * since this whole function's body has exactly one path out of the
     * loop (break/continue only, no returns inside it). */
    unsigned char(*batch_bufs)[65535] = malloc(sizeof(*batch_bufs) * H3_RECV_BATCH);
    struct sockaddr_storage *batch_peers = malloc(sizeof(*batch_peers) * H3_RECV_BATCH);
    char(*batch_cmsgs)[512] = malloc(sizeof(*batch_cmsgs) * H3_RECV_BATCH);
    struct iovec *batch_iovs = malloc(sizeof(*batch_iovs) * H3_RECV_BATCH);
    struct mmsghdr *batch_msgs = malloc(sizeof(*batch_msgs) * H3_RECV_BATCH);
    if (!batch_bufs || !batch_peers || !batch_cmsgs || !batch_iovs || !batch_msgs) {
        free(batch_bufs);
        free(batch_peers);
        free(batch_cmsgs);
        free(batch_iovs);
        free(batch_msgs);
        free(pkt_buf);
        close(epoll_fd);
        err.error.err_i16 = -1;
        lsquic_engine_destroy(engine);
        ctx->engine = NULL;
        return err;
    }
#endif

    /* Deferred-response queue, created after every early-return path above.
     * Without one (fd exhaustion) cwist_async_defer() fails on this loop's
     * streams and handlers answer inline. */
    struct cwist_h3_async_queue *async_q = h3_async_queue_create();
#ifdef __linux__
    if (async_q) {
        struct epoll_event wev = {.events = EPOLLIN, .data.fd = async_q->wake_rd};
        if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, async_q->wake_rd, &wev) < 0) {
            cwist_h3_async_queue_release(async_q);
            async_q = NULL;
        }
    }
#endif
    __atomic_store_n(&ctx->async_queue, async_q, __ATOMIC_RELEASE);

    /* running is a public volatile int another thread clears to stop the
     * loop; access it atomically (#351). */
    while (ctx && __atomic_load_n(&ctx->running, __ATOMIC_ACQUIRE) &&
           atomic_load(&g_cwist_running)) {
        int diff = 100000;
        int timeout_ms = 50;
        bool has_tick = lsquic_engine_earliest_adv_tick(engine, &diff);
        if (has_tick) {
            if (diff <= 0)
                timeout_ms = 0;
            else if (diff < 1000)
                timeout_ms = 0;
            else if (diff > 1000000)
                timeout_ms = 1000;
            else
                timeout_ms = (diff + 999) / 1000;
        }
        if (lsquic_engine_has_unsent_packets(engine)) {
            timeout_ms = 0;
        }

#ifdef __linux__
        struct epoll_event events[2];
        int pret = epoll_wait(epoll_fd, events, 2, timeout_ms);
        if (pret < 0) {
            if (errno == EINTR) continue;
            break;
        }
        bool can_read = false;
        bool udp_failed = false;
        for (int ei = 0; ei < pret; ei++) {
            if (events[ei].data.fd != udp_fd) continue; /* wake fd: drained below */
            if (events[ei].events & (EPOLLERR | EPOLLHUP)) udp_failed = true;
            if (events[ei].events & EPOLLIN) can_read = true;
        }
        if (udp_failed) {
            fprintf(stderr, "[HTTP/3] UDP socket error, exiting loop.\n");
            break;
        }
#else
        struct pollfd pfds[2] = {{.fd = udp_fd, .events = POLLIN},
                                 {.fd = async_q ? async_q->wake_rd : -1, .events = POLLIN}};
        int pret = poll(pfds, 2, timeout_ms);
        struct pollfd pfd = pfds[0];

        if (pret < 0) {
            if (errno == EINTR) continue;
            if (errno == EBADF) {
                fprintf(stderr, "[HTTP/3] UDP socket closed, exiting loop.\n");
                break;
            }
            break;
        }

        if (pret > 0 && (pfd.revents & (POLLERR | POLLNVAL))) {
            fprintf(stderr, "[HTTP/3] UDP socket error, exiting loop.\n");
            break;
        }
        bool can_read = (pret > 0 && (pfd.revents & POLLIN));
#endif

#if defined(__linux__) && defined(_GNU_SOURCE)
#define H3_RECV_MAX_BATCHES_PER_TICK 32
        if (can_read) {
            /* batch_bufs/batch_peers/batch_cmsgs/batch_iovs/batch_msgs are
             * heap-allocated once above the outer loop now - see the
             * comment by their malloc()s. Cap batches per tick so a UDP flood
             * cannot starve lsquic_engine_process_conns(), h3_async_drain(),
             * or graceful shutdown. */
            for (int batch_iter = 0; batch_iter < H3_RECV_MAX_BATCHES_PER_TICK; batch_iter++) {
                for (int b = 0; b < H3_RECV_BATCH; b++) {
                    batch_iovs[b].iov_base = batch_bufs[b];
                    batch_iovs[b].iov_len = sizeof(batch_bufs[b]);
                    memset(&batch_msgs[b], 0, sizeof(batch_msgs[b]));
                    batch_msgs[b].msg_hdr.msg_name = &batch_peers[b];
                    batch_msgs[b].msg_hdr.msg_namelen = sizeof(batch_peers[b]);
                    batch_msgs[b].msg_hdr.msg_iov = &batch_iovs[b];
                    batch_msgs[b].msg_hdr.msg_iovlen = 1;
                    batch_msgs[b].msg_hdr.msg_control = batch_cmsgs[b];
                    batch_msgs[b].msg_hdr.msg_controllen = sizeof(batch_cmsgs[b]);
                }

                int nmsgs = recvmmsg(udp_fd, batch_msgs, H3_RECV_BATCH, MSG_DONTWAIT, NULL);
                if (nmsgs <= 0) {
                    if (nmsgs < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                        if (errno == ECONNREFUSED || errno == ENETUNREACH || errno == EHOSTUNREACH)
                            continue;
                        if (errno == EBADF) break;
                    }
                    break;
                }

                for (int b = 0; b < nmsgs; b++) {
                    size_t nr = (size_t)batch_msgs[b].msg_len;
                    if (nr == 0) continue;

                    struct sockaddr_storage cur_local_addr;
                    memset(&cur_local_addr, 0, sizeof(cur_local_addr));
                    socklen_t cur_local_len = local_addr_len;
                    if (local_addr_len) memcpy(&cur_local_addr, &local_addr, local_addr_len);

                    int ecn = 0;
                    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&batch_msgs[b].msg_hdr); cmsg != NULL;
                         cmsg = CMSG_NXTHDR(&batch_msgs[b].msg_hdr, cmsg)) {
                        if (cmsg->cmsg_level == IPPROTO_IP) {
#ifdef IP_PKTINFO
                            if (cmsg->cmsg_type == IP_PKTINFO &&
                                cmsg->cmsg_len >= CMSG_LEN(sizeof(struct in_pktinfo))) {
                                struct in_pktinfo pi;
                                memcpy(&pi, CMSG_DATA(cmsg), sizeof(pi));
                                if (pi.ipi_addr.s_addr != INADDR_ANY) {
                                    memset(&cur_local_addr, 0, sizeof(cur_local_addr));
                                    struct sockaddr_in *sin = (struct sockaddr_in *)&cur_local_addr;
                                    sin->sin_family = AF_INET;
                                    sin->sin_addr = pi.ipi_addr;
                                    sin->sin_port = h3_local_port(&local_addr, local_addr_len);
                                    cur_local_len = sizeof(struct sockaddr_in);
                                }
                            }
#endif
#ifdef IP_TOS
                            if (cmsg->cmsg_type == IP_TOS) {
                                if (cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
                                    int tos = 0;
                                    memcpy(&tos, CMSG_DATA(cmsg), sizeof(tos));
                                    ecn = tos & 0x3;
                                } else if (cmsg->cmsg_len >= CMSG_LEN(sizeof(uint8_t))) {
                                    uint8_t tos = 0;
                                    memcpy(&tos, CMSG_DATA(cmsg), sizeof(tos));
                                    ecn = tos & 0x3;
                                }
                            }
#endif
                        } else if (cmsg->cmsg_level == IPPROTO_IPV6) {
#ifdef IPV6_PKTINFO
                            if (cmsg->cmsg_type == IPV6_PKTINFO &&
                                cmsg->cmsg_len >= CMSG_LEN(sizeof(struct in6_pktinfo))) {
                                struct in6_pktinfo pi6;
                                memcpy(&pi6, CMSG_DATA(cmsg), sizeof(pi6));
                                if (memcmp(&pi6.ipi6_addr, &in6addr_any,
                                           sizeof(struct in6_addr)) != 0) {
                                    memset(&cur_local_addr, 0, sizeof(cur_local_addr));
                                    struct sockaddr_in6 *sin6 =
                                        (struct sockaddr_in6 *)&cur_local_addr;
                                    sin6->sin6_family = AF_INET6;
                                    sin6->sin6_addr = pi6.ipi6_addr;
                                    sin6->sin6_port = h3_local_port(&local_addr, local_addr_len);
                                    cur_local_len = sizeof(struct sockaddr_in6);
                                }
                            }
#endif
#ifdef IPV6_TCLASS
                            if (cmsg->cmsg_type == IPV6_TCLASS) {
                                if (cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
                                    int tclass = 0;
                                    memcpy(&tclass, CMSG_DATA(cmsg), sizeof(tclass));
                                    ecn = tclass & 0x3;
                                } else if (cmsg->cmsg_len >= CMSG_LEN(sizeof(uint8_t))) {
                                    uint8_t tclass = 0;
                                    memcpy(&tclass, CMSG_DATA(cmsg), sizeof(tclass));
                                    ecn = tclass & 0x3;
                                }
                            }
#endif
                        }
                    }

                    cwist_h3_normalize_packet_addrs(&cur_local_addr, &cur_local_len,
                                                    &batch_peers[b]);
                    lsquic_engine_packet_in(engine, batch_bufs[b], nr,
                                            cur_local_len ? (struct sockaddr *)&cur_local_addr
                                                          : NULL,
                                            (struct sockaddr *)&batch_peers[b], ctx, ecn);
                }
                if (nmsgs < H3_RECV_BATCH) break;
            }
        }
#else
#define H3_RECV_MAX_PACKETS_PER_TICK 1024
        if (can_read) {
            for (int pkt_iter = 0; pkt_iter < H3_RECV_MAX_PACKETS_PER_TICK; pkt_iter++) {
                struct sockaddr_storage peer_addr;
                socklen_t peer_addr_len = sizeof(peer_addr);
                struct sockaddr_storage cur_local_addr;
                memset(&cur_local_addr, 0, sizeof(cur_local_addr));
                socklen_t cur_local_len = local_addr_len;
                if (local_addr_len) memcpy(&cur_local_addr, &local_addr, local_addr_len);

                struct msghdr msg = {0};
                struct iovec iov = {pkt_buf, 65535};
                msg.msg_name = &peer_addr;
                msg.msg_namelen = peer_addr_len;
                msg.msg_iov = &iov;
                msg.msg_iovlen = 1;

                char cmsg_buf[512];
                msg.msg_control = cmsg_buf;
                msg.msg_controllen = sizeof(cmsg_buf);

                ssize_t nr = recvmsg(udp_fd, &msg, MSG_DONTWAIT);
                if (nr <= 0) {
                    if (nr < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                        if (errno == ECONNREFUSED || errno == ENETUNREACH ||
                            errno == EHOSTUNREACH) {
                            continue;
                        }
                        if (errno == EBADF) {
                            fprintf(stderr, "[HTTP/3] UDP socket closed.\n");
                            break;
                        }
                    }
                    break;
                }

                int ecn = 0;
                for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL;
                     cmsg = CMSG_NXTHDR(&msg, cmsg)) {
                    if (cmsg->cmsg_level == IPPROTO_IP) {
#ifdef IP_PKTINFO
                        if (cmsg->cmsg_type == IP_PKTINFO &&
                            cmsg->cmsg_len >= CMSG_LEN(sizeof(struct in_pktinfo))) {
                            struct in_pktinfo pi;
                            memcpy(&pi, CMSG_DATA(cmsg), sizeof(pi));
                            if (pi.ipi_addr.s_addr != INADDR_ANY) {
                                memset(&cur_local_addr, 0, sizeof(cur_local_addr));
                                struct sockaddr_in *sin = (struct sockaddr_in *)&cur_local_addr;
                                sin->sin_family = AF_INET;
                                sin->sin_addr = pi.ipi_addr;
                                sin->sin_port = h3_local_port(&local_addr, local_addr_len);
                                cur_local_len = sizeof(struct sockaddr_in);
                            }
                        }
#endif
#ifdef IP_TOS
                        if (cmsg->cmsg_type == IP_TOS) {
                            if (cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
                                int tos = 0;
                                memcpy(&tos, CMSG_DATA(cmsg), sizeof(tos));
                                ecn = tos & 0x3;
                            } else if (cmsg->cmsg_len >= CMSG_LEN(sizeof(uint8_t))) {
                                uint8_t tos = 0;
                                memcpy(&tos, CMSG_DATA(cmsg), sizeof(tos));
                                ecn = tos & 0x3;
                            }
                        }
#endif
                    } else if (cmsg->cmsg_level == IPPROTO_IPV6) {
#ifdef IPV6_PKTINFO
                        if (cmsg->cmsg_type == IPV6_PKTINFO &&
                            cmsg->cmsg_len >= CMSG_LEN(sizeof(struct in6_pktinfo))) {
                            struct in6_pktinfo pi6;
                            memcpy(&pi6, CMSG_DATA(cmsg), sizeof(pi6));
                            if (memcmp(&pi6.ipi6_addr, &in6addr_any, sizeof(struct in6_addr)) !=
                                0) {
                                memset(&cur_local_addr, 0, sizeof(cur_local_addr));
                                struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)&cur_local_addr;
                                sin6->sin6_family = AF_INET6;
                                sin6->sin6_addr = pi6.ipi6_addr;
                                sin6->sin6_port = h3_local_port(&local_addr, local_addr_len);
                                cur_local_len = sizeof(struct sockaddr_in6);
                            }
                        }
#endif
#ifdef IPV6_TCLASS
                        if (cmsg->cmsg_type == IPV6_TCLASS) {
                            if (cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
                                int tclass = 0;
                                memcpy(&tclass, CMSG_DATA(cmsg), sizeof(tclass));
                                ecn = tclass & 0x3;
                            } else if (cmsg->cmsg_len >= CMSG_LEN(sizeof(uint8_t))) {
                                uint8_t tclass = 0;
                                memcpy(&tclass, CMSG_DATA(cmsg), sizeof(tclass));
                                ecn = tclass & 0x3;
                            }
                        }
#endif
                    }
                }

                cwist_h3_normalize_packet_addrs(&cur_local_addr, &cur_local_len, &peer_addr);
                lsquic_engine_packet_in(engine, pkt_buf, (size_t)nr,
                                        cur_local_len ? (struct sockaddr *)&cur_local_addr : NULL,
                                        (struct sockaddr *)&peer_addr, ctx, ecn);
            }
        }
#endif

        /* Completions from producer threads: attach before processing so
         * their writes go out in this iteration. Cheap when empty. */
        if (async_q) h3_async_drain(async_q);

        lsquic_engine_process_conns(engine);
        if (lsquic_engine_has_unsent_packets(engine)) {
            lsquic_engine_send_unsent_packets(engine);
        }
    }

#ifdef __linux__
    if (epoll_fd >= 0) close(epoll_fd);
#endif

#if defined(__linux__) && defined(_GNU_SOURCE)
    free(batch_bufs);
    free(batch_peers);
    free(batch_cmsgs);
    free(batch_iovs);
    free(batch_msgs);
#endif

    free(pkt_buf);
    if (ctx && ctx->engine) {
        cwist_h3_engine_graceful_stop(ctx);
        h3_early_clear_engine((lsquic_engine_t *)ctx->engine);
        lsquic_engine_destroy((lsquic_engine_t *)ctx->engine);
        ctx->engine = NULL;
        cwist_h3_hset_sweep(ctx);
    }
    if (async_q) {
        /* Streams are gone with the engine: later completions are dropped. */
        __atomic_store_n(&ctx->async_queue, NULL, __ATOMIC_RELEASE);
        h3_async_queue_close(async_q);
        cwist_h3_async_queue_release(async_q);
    }
    err.error.err_i16 = 0;
    return err;
}

/* ------------------------------------------------------------------ */
/* Push, Priority, and 0-RTT APIs                                     */
/* ------------------------------------------------------------------ */

/**
 * @brief Enable or disable HTTP/3 server push for this context.
 * Takes effect at cwist_http3_server_loop() time (lsquic engine setting).
 */
void cwist_http3_set_push_enabled(cwist_http3_context *ctx, int enabled) {
    if (ctx) ctx->push_enabled = enabled;
}

/**
 * @brief Enable or disable TLS 1.3 early data (0-RTT) on the context.
 *
 * Enabling also arms the replay guard (only bodiless GET, HEAD and OPTIONS
 * are served from early data) unless the application overrides it with
 * cwist_http3_set_early_data_guard().
 */
void cwist_http3_set_early_data(cwist_http3_context *ctx, bool enabled) {
    if (!ctx) return;
    pthread_rwlock_wrlock(&ctx->ssl_ctx_lock);
    if (ctx->ssl_ctx) {
        SSL_CTX_set_early_data_enabled(ctx->ssl_ctx, enabled ? 1 : 0);
        if (enabled) {
            /* Replay protection is opt-out: restrict 0-RTT requests to safe
             * methods unless the application overrides the guard. */
            __atomic_store_n(&ctx->early_data_guard, 1, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&ctx->early_data_enabled, enabled ? 1 : 0, __ATOMIC_RELEASE);
    }
    pthread_rwlock_unlock(&ctx->ssl_ctx_lock);
}

/**
 * @brief Enable or disable the 0-RTT replay guard.
 *
 * While armed, requests received before the TLS handshake completes are
 * refused with 425 (RFC 8470 section 5.2) unless they are GET, HEAD or
 * OPTIONS without a body, and at most H3_EARLY_MAX_REQUESTS per connection.
 */
void cwist_http3_set_early_data_guard(cwist_http3_context *ctx, int enabled) {
    if (ctx) __atomic_store_n(&ctx->early_data_guard, enabled ? 1 : 0, __ATOMIC_RELEASE);
}

/**
 * @brief String-based idempotency check (RFC 9110), used by tests and
 *        external checks.
 * @retval 1 The method is idempotent (GET/HEAD/PUT/DELETE/OPTIONS/TRACE).
 * @retval 0 NULL input or a non-idempotent/unknown method.
 */
int cwist_http3_method_is_idempotent(const char *method_str) {
    if (!method_str) return 0;
    /* TRACE is absent from cwist_http_method_t; match it by name. */
    if (strcasecmp(method_str, "TRACE") == 0) return 1;
    return h3_method_is_idempotent(cwist_http_string_to_method(method_str)) ? 1 : 0;
}

/**
 * @brief Promise a pushed resource from inside a request handler.
 * @param req Request whose stream anchors the push: the HTTP/3 request
 *            being handled on this thread.
 * @param path Request path for the pushed resource.
 * @param content_type Ignored; a response field, not valid in a push
 *                     request set.
 * @retval 0 Push stream created.
 * @retval -1 Bad arguments, a request that is not the one being handled,
 *         no connection, or push not negotiated.
 *
 * Builds a request header set (:method GET, :scheme https, :path from
 * @p path, :authority copied from the original request's Host or
 * "localhost").
 */
int cwist_http3_push_resource(cwist_http_request *req, const char *path, const char *content_type) {
    if (!req || !path) return -1;
    /* Only the HTTP/3 request being handled on this thread has a stream to
     * push on. req->private_data is not one inside an app route handler,
     * nor for a request from another transport. */
    lsquic_stream_t *stream = h3_handler_stream(req);
    if (!stream) return -1;
    lsquic_conn_t *conn = lsquic_stream_conn(stream);
    if (!conn || !lsquic_conn_is_push_enabled(conn)) return -1;
    (void)content_type; /* response field; not valid in a push request set */

    /* Build push headers (a request header set needs :method, :scheme,
     * :authority, :path; content-type is a response field and is omitted) */
    struct lsxpack_header headers_arr[4];
    char hbuf[2048];
    h3_hdr_out hdrs = {.arr = headers_arr, .max = 4, .buf = hbuf, .cap = sizeof(hbuf)};

    /* :authority: copy from the original request if available. */
    const char *authority = cwist_http_header_get(req->headers, "host");
    if (!h3_hdr_out_add_str(&hdrs, ":method", "GET") ||
        /* HTTP/3 is always over QUIC/TLS. */
        !h3_hdr_out_add_str(&hdrs, ":scheme", "https") ||
        !h3_hdr_out_add_str(&hdrs, ":path", path) ||
        !h3_hdr_out_add_str(&hdrs, ":authority", authority ? authority : "localhost")) {
        return -1;
    }

    lsquic_http_headers_t headers = {
        .count = (unsigned)hdrs.count,
        .headers = headers_arr,
    };

    return lsquic_conn_push_stream(conn, NULL, stream, &headers);
}

/**
 * @brief Deprecated and always refused: returns -1.
 *
 * lsquic_stream_set_priority() on a request stream emits a PRIORITY_UPDATE
 * frame on the control stream, which violates RFC 9218 (PRIORITY_UPDATE may
 * only reference client-opened streams).  Strict stacks (Firefox/neqo) then
 * kill the connection with H3_FRAME_UNEXPECTED. Use the RFC 9218 `Priority`
 * header instead.  See the deprecation note in
 * include/cwist/net/http/http3.h.
 */
int cwist_http3_set_stream_priority(cwist_http_request *req, unsigned priority) {
    (void)req;
    (void)priority;
    CWIST_LOG_WARN("[HTTP/3] cwist_http3_set_stream_priority() is deprecated "
                   "and refused (RFC 9218 violation); use the Priority header");
    return -1;
}

/* ------------------------------------------------------------------ */
/* WebTransport API                                                   */
/* ------------------------------------------------------------------ */

/**
 * @brief Register the WebTransport session handler (extended CONNECT).
 *
 * When set, the server loop enables the lsquic WebTransport settings and
 * extended-CONNECT requests with :protocol "webtransport" are handed to this
 * handler via cwist_h3_wt_on_session_open().
 */
void cwist_http3_set_webtransport_handler(cwist_http3_context *ctx,
                                          cwist_webtransport_handler_func handler) {
    if (ctx) ctx->wt_handler = handler;
}

/**
 * @brief Register the callback invoked for every new WebTransport stream.
 * @param user_ctx Passed through as the second argument of @p handler.
 */
void cwist_webtransport_set_new_stream_handler(cwist_http3_context *ctx,
                                               void (*handler)(void *stream, void *user_ctx),
                                               void *user_ctx) {
    if (ctx) {
        ctx->wt_new_stream_handler = handler;
        ctx->wt_new_stream_ctx = user_ctx;
    }
}

#ifdef CWIST_WEBTRANSPORT_SERVER

/**
 * @brief Read from a WebTransport stream (WebTransport server build).
 * @param stream Stream handle (opaque cwist_wt_handle_t).
 * @return Bytes read, or -1 on bad arguments/invalid handle.
 */
ssize_t cwist_webtransport_read(void *stream, void *buf, size_t len) {
    if (!stream || !buf) return -1;
    lsquic_stream_t *s = cwist_wt_handle_stream(stream);
    if (!s) return -1;
    ssize_t n = lsquic_stream_read(s, buf, len);
#ifdef CWIST_WT_STOCK_LSQUIC
    /* FIN consumed: stop on_read, which would otherwise keep firing on a
     * stream the app has finished reading but not closed. */
    if (n == 0) lsquic_stream_wantread(s, 0);
#endif
    return n;
}

/**
 * @brief Write to a WebTransport stream (WebTransport server build).
 * @param stream Stream handle (opaque cwist_wt_handle_t).
 * @return Bytes written, or -1 on bad arguments/invalid handle.
 */
ssize_t cwist_webtransport_write(void *stream, const void *data, size_t len) {
    if (!stream || !data) return -1;
    lsquic_stream_t *s = cwist_wt_handle_stream(stream);
    if (!s) return -1;
    return lsquic_stream_write(s, data, len);
}

/**
 * @brief Flush a WebTransport stream (WebTransport server build).
 * @retval 0 Flushed.
 * @retval -1 Bad arguments or invalid handle.
 */
int cwist_webtransport_flush(void *stream) {
    if (!stream) return -1;
    lsquic_stream_t *s = cwist_wt_handle_stream(stream);
    if (!s) return -1;
    return lsquic_stream_flush(s);
}

/**
 * @brief Close a WebTransport stream (WebTransport server build).
 * @retval 0 Closed.
 * @retval -1 Bad arguments or invalid handle.
 */
int cwist_webtransport_close_stream(void *stream) {
    if (!stream) return -1;
    cwist_wt_handle_t *h = cwist_wt_handle_cast(stream, CWIST_WT_HANDLE_STREAM);
    if (!h) return -1;
    lsquic_stream_t *s = (lsquic_stream_t *)h->ptr;
    h->ptr = NULL;
    return lsquic_stream_close(s);
}

#ifdef CWIST_WT_STOCK_LSQUIC

/**
 * @brief Open a bidirectional WebTransport stream: unsupported on stock
 *        lsquic, which cannot open server-initiated WebTransport streams.
 * @retval -1 Always.
 */
int cwist_webtransport_open_bidi_stream(void *session) {
    (void)session;
    return -1;
}

/**
 * @brief Open a unidirectional WebTransport stream: unsupported on stock
 *        lsquic, which cannot open server-initiated WebTransport streams.
 * @retval -1 Always.
 */
int cwist_webtransport_open_uni_stream(void *session) {
    (void)session;
    return -1;
}

#else /* CWIST_WT_SESSION_API */

static int h3_wt_finish_opened_stream(lsquic_stream_t *stream) {
    if (!stream) return -1;
    /* lsquic_wt_open_bidi()/uni() invokes wt_on_new_stream() ->
     * cwist_h3_wt_on_stream() synchronously, which allocates the single
     * cwist_wt_handle_t owned by wctx->app_ctx (freed by
     * cwist_h3_wt_on_stream_close()) and notifies wt_new_stream_handler. */
    cwist_wt_handle_t *stream_handle = (cwist_wt_handle_t *)lsquic_wt_stream_get_ctx(stream);
    if (!stream_handle) {
        lsquic_stream_close(stream);
        return -1;
    }
    if (!(stream_handle->flags & CWIST_WT_HANDLE_FLAG_NOTIFIED)) {
        lsquic_wt_session_t *sess = lsquic_wt_session_from_stream(stream);
        if (sess) {
            lsquic_conn_t *conn = lsquic_wt_session_conn(sess);
            cwist_http3_context *ctx = h3_shared_ctx(conn);
            if (ctx && ctx->wt_new_stream_handler) {
                stream_handle->flags |= CWIST_WT_HANDLE_FLAG_NOTIFIED;
                ctx->wt_new_stream_handler(stream_handle, ctx->wt_new_stream_ctx);
            }
        }
    }
    return 0;
}

/**
 * @brief Open a bidirectional WebTransport stream (WebTransport server
 *        build).
 * @param session Session handle (opaque cwist_wt_handle_t).
 * @retval 0 Stream opened (and reported to the new-stream handler when one
 *         is registered).
 * @retval -1 Bad arguments, invalid session, stream open failure, or handle
 *         allocation failure.
 */
int cwist_webtransport_open_bidi_stream(void *session) {
    if (!session) return -1;
    cwist_wt_handle_t *session_handle = cwist_wt_handle_cast(session, CWIST_WT_HANDLE_SESSION);
    lsquic_wt_session_t *raw_session =
        session_handle ? (lsquic_wt_session_t *)session_handle->ptr : NULL;
    if (!raw_session) return -1;
    return h3_wt_finish_opened_stream(lsquic_wt_open_bidi(raw_session));
}

/**
 * @brief Open a unidirectional WebTransport stream (WebTransport server
 *        build).
 * @param session Session handle (opaque cwist_wt_handle_t).
 * @retval 0 Stream opened (and reported to the new-stream handler when one
 *         is registered).
 * @retval -1 Bad arguments, invalid session, stream open failure, or handle
 *         allocation failure.
 */
int cwist_webtransport_open_uni_stream(void *session) {
    if (!session) return -1;
    cwist_wt_handle_t *session_handle = cwist_wt_handle_cast(session, CWIST_WT_HANDLE_SESSION);
    lsquic_wt_session_t *raw_session =
        session_handle ? (lsquic_wt_session_t *)session_handle->ptr : NULL;
    if (!raw_session) return -1;
    return h3_wt_finish_opened_stream(lsquic_wt_open_uni(raw_session));
}

#endif /* CWIST_WT_STOCK_LSQUIC */

#else /* CWIST_WEBTRANSPORT_SERVER */

/**
 * @brief Stub used when the WebTransport server is not compiled in: always -1.
 */
ssize_t cwist_webtransport_read(void *stream, void *buf, size_t len) {
    (void)stream;
    (void)buf;
    (void)len;
    return -1;
}

/**
 * @brief Stub used when the WebTransport server is not compiled in: always -1.
 */
ssize_t cwist_webtransport_write(void *stream, const void *data, size_t len) {
    (void)stream;
    (void)data;
    (void)len;
    return -1;
}

/**
 * @brief Stub used when the WebTransport server is not compiled in: always -1.
 */
int cwist_webtransport_flush(void *stream) {
    (void)stream;
    return -1;
}

/**
 * @brief Stub used when the WebTransport server is not compiled in: always -1.
 */
int cwist_webtransport_close_stream(void *stream) {
    (void)stream;
    return -1;
}

/**
 * @brief Stub used when the WebTransport server is not compiled in: always -1.
 */
int cwist_webtransport_open_bidi_stream(void *session) {
    (void)session;
    return -1;
}

/**
 * @brief Stub used when the WebTransport server is not compiled in: always -1.
 */
int cwist_webtransport_open_uni_stream(void *session) {
    (void)session;
    return -1;
}

#endif /* CWIST_WEBTRANSPORT_SERVER */

/* ------------------------------------------------------------------ */
/* Resilience knobs                                                   */
/* ------------------------------------------------------------------ */

/**
 * @brief Set the connection idle timeout (milliseconds; <= 0 keeps lsquic's
 * default of 30 s). lsquic counts whole seconds: values round up, and
 * anything above 600 s is capped at 600 s. Takes effect at
 * cwist_http3_server_loop() time.
 */
void cwist_http3_set_idle_timeout(cwist_http3_context *ctx, int ms) {
    if (ctx) ctx->idle_timeout_ms = ms > 0 ? ms : 0;
}

/**
 * @brief Set the handshake timeout (milliseconds, <= 0 keeps lsquic's
 * default).
 * Takes effect at cwist_http3_server_loop() time.
 */
void cwist_http3_set_handshake_timeout(cwist_http3_context *ctx, int ms) {
    if (ctx) ctx->handshake_timeout_ms = ms > 0 ? ms : 0;
}

/**
 * @brief Set the keep-alive ping period (milliseconds, <= 0 keeps lsquic's
 * default). Rounded up to whole seconds. Takes effect at
 * cwist_http3_server_loop() time.
 */
void cwist_http3_set_ping_period(cwist_http3_context *ctx, int ms) {
    if (ctx) ctx->ping_period_ms = ms > 0 ? ms : 0;
}

/**
 * @brief Set the no-progress timeout (milliseconds, <= 0 keeps lsquic's
 * default). Rounded up to whole seconds. Takes effect at
 * cwist_http3_server_loop() time.
 */
void cwist_http3_set_noprogress_timeout(cwist_http3_context *ctx, int ms) {
    if (ctx) ctx->noprogress_timeout_ms = ms > 0 ? ms : 0;
}

/* ------------------------------------------------------------------ */
/* Datagram API                                                       */
/* ------------------------------------------------------------------ */

/**
 * @brief Enable or disable H3 datagrams for this context.
 *
 * Note: enabling WebTransport forces the datagram engine settings on
 * regardless of this knob.
 */
void cwist_http3_set_datagram_enabled(cwist_http3_context *ctx, int enabled) {
    if (ctx) ctx->datagram_enabled = enabled;
}

/**
 * @brief Register the callback for incoming H3/WebTransport datagrams.
 * @param user_ctx Passed through as the last argument of @p cb.
 */
void cwist_http3_set_datagram_callback(cwist_http3_context *ctx,
                                       void (*cb)(const void *data, size_t len, void *user_ctx),
                                       void *user_ctx) {
    if (ctx) {
        ctx->datagram_cb = cb;
        ctx->datagram_user_ctx = user_ctx;
    }
}

void cwist_http3_set_datagram_conn_callback(cwist_http3_context *ctx,
                                            void (*cb)(void *conn, const void *data, size_t len,
                                                       void *user_ctx),
                                            void *user_ctx) {
    if (ctx) {
        ctx->datagram_conn_cb = cb;
        ctx->datagram_conn_user_ctx = user_ctx;
    }
}

/**
 * @brief Queue an outgoing H3 datagram on a connection, on its engine thread
 *        (the caller holds no lock; only this thread frees @p cc).
 */
static int h3_dgram_send_local(h3_conn_ctx_t *cc, const void *prefix, size_t prefix_len,
                               const void *data, size_t len) {
    if (len > SIZE_MAX - prefix_len) return -1;
    size_t total = prefix_len + len;
    lsquic_conn_t *c = cc->conn;
    pthread_mutex_lock(&cc->dgram_lock);
#ifdef CWIST_WT_SESSION_API
    int routed = h3_dgc_send_locked(cc, prefix, prefix_len, data, len, true);
    if (routed != 1) {
        pthread_mutex_unlock(&cc->dgram_lock);
        return routed; /* 0 queued on the channel, -1 refused */
    }
#endif
    if (!h3_dgram_room_locked(cc, total)) {
        pthread_mutex_unlock(&cc->dgram_lock);
        return -1;
    }
    size_t previous_min = lsquic_conn_get_min_datagram_size(c);
    bool raise_min = total > previous_min;
    if (raise_min && lsquic_conn_set_min_datagram_size(c, total) != 0) {
        pthread_mutex_unlock(&cc->dgram_lock);
        return -1;
    }
    h3_dgram_node_t *node = h3_dgram_node_new_prefixed(prefix, prefix_len, data, len);
    if (!node) {
        if (raise_min) lsquic_conn_set_min_datagram_size(c, previous_min);
        pthread_mutex_unlock(&cc->dgram_lock);
        return -1;
    }
    h3_dgram_append_locked(cc, &cc->dgram_head, &cc->dgram_tail, node);
    pthread_mutex_unlock(&cc->dgram_lock);
    lsquic_conn_want_datagram_write(c, 1);
    return 0;
}

/**
 * @brief Queue an outgoing H3 datagram from a thread other than the
 *        connection's engine thread. The caller holds the registry stripe
 *        lock, which keeps @p cc alive. No lsquic call is made here: the
 *        engine thread is woken through its async queue and arms lsquic in
 *        h3_dgram_kick().
 */
static int h3_dgram_send_remote(h3_conn_ctx_t *cc, const void *prefix, size_t prefix_len,
                                const void *data, size_t len) {
    if (len > SIZE_MAX - prefix_len) return -1;
    size_t total = prefix_len + len;
    struct cwist_h3_async_queue *aq = (struct cwist_h3_async_queue *)__atomic_load_n(
        &cc->h3_ctx->async_queue, __ATOMIC_ACQUIRE);
    if (!aq) return -1; /* no way to wake the engine thread */
    h3_async_node *kick = NULL;
    pthread_mutex_lock(&cc->dgram_lock);
    int rc = 1;
#ifdef CWIST_WT_SESSION_API
    rc = h3_dgc_send_locked(cc, prefix, prefix_len, data, len, false);
#endif
    if (rc == 1) {
        rc = -1;
        if (h3_dgram_room_locked(cc, total)) {
            h3_dgram_node_t *node = h3_dgram_node_new_prefixed(prefix, prefix_len, data, len);
            if (node) {
                node->unchecked = 1;
                h3_dgram_append_locked(cc, &cc->dgram_head, &cc->dgram_tail, node);
                rc = 0;
            }
        }
    }
    if (rc == 0 && !cc->dgram_kick) {
        kick = h3_async_node_new();
        if (kick) {
            kick->dgram_conn = cc->conn;
            cc->dgram_kick = 1;
        }
        /* Without a kick node the datagram waits for the next one, or for
         * the engine's own next datagram write. */
    }
    pthread_mutex_unlock(&cc->dgram_lock);
    /* The queue lives until the loop exits, after the engine (and with it
     * every registered connection) is gone. */
    if (kick) h3_async_queue_push(aq, kick);
    return rc;
}

static int h3_send_datagram_prefixed(lsquic_conn_t *c, const void *prefix, size_t prefix_len,
                                     const void *data, size_t len) {
    if (!c || !data || len == 0 || len > SIZE_MAX - prefix_len) return -1;

    size_t b = h3_reg_bucket(c);
    pthread_mutex_t *lk = h3_reg_lock_for(b);
    pthread_mutex_lock(lk);
    h3_conn_ctx_t *cc = h3_reg_find_locked(c, b);
    if (!cc) {
        pthread_mutex_unlock(lk);
        return -1;
    }
    if (pthread_equal(cc->owner, pthread_self())) {
        /* Only this thread frees cc, so it outlives the lock. */
        pthread_mutex_unlock(lk);
        return h3_dgram_send_local(cc, prefix, prefix_len, data, len);
    }
    int rc = h3_dgram_send_remote(cc, prefix, prefix_len, data, len);
    pthread_mutex_unlock(lk);
    return rc;
}

/**
 * @brief Queue an outgoing H3 datagram on a connection.
 * @param conn lsquic connection (as seen in cwist_http_request::private_data
 *             chains); used to find the per-connection queue.
 * @param data Payload to copy.
 * @param len Payload length.
 * @retval 0 Datagram queued; lsquic is signaled to drain it via the
 *         on_dg_write callback.
 * @retval -1 Bad arguments, a connection that is not (or no longer) open,
 *         a full queue (H3_DGRAM_QUEUE_MAX datagrams or H3_DGRAM_QUEUE_BYTES
 *         bytes), a payload above the peer's advertised limit, or OOM
 *         (nothing queued).
 *
 * Thread-safe. On the connection's engine thread the payload is checked
 * against the peer's limit and lsquic is armed directly. From any other
 * thread the payload is queued and the engine thread is woken to arm lsquic;
 * a payload over the peer's limit is then dropped there instead of being
 * refused here. A connection that has closed is refused, not touched.
 */
int cwist_http3_send_datagram(void *conn, const void *data, size_t len) {
    return h3_send_datagram_prefixed((lsquic_conn_t *)conn, NULL, 0, data, len);
}

void *cwist_http3_request_conn(const cwist_http_request *req) {
    lsquic_stream_t *stream = h3_handler_stream(req);
    return stream ? (void *)lsquic_stream_conn(stream) : NULL;
}

#ifdef CWIST_WEBTRANSPORT_SERVER

#ifdef CWIST_WT_STOCK_LSQUIC

/**
 * @brief Send a datagram on a WebTransport session (stock lsquic backend).
 * @param session Session handle (opaque cwist_wt_handle_t).
 * @return @p len once queued, or -1 on bad arguments, an invalid handle, a
 *         payload over cwist_webtransport_max_datagram_size(), or OOM.
 *         cwist_http3_send_datagram() copies the payload, so it is staged
 *         on the stack.
 *
 * Prefixes the session's quarter stream id (RFC 9297 Section 2.1) and
 * queues the datagram on the connection like cwist_http3_send_datagram().
 */
ssize_t cwist_webtransport_send_datagram(void *session, const void *data, size_t len) {
    if (!session || !data || len == 0) return -1;
    cwist_wt_handle_t *h = cwist_wt_handle_cast(session, CWIST_WT_HANDLE_SESSION);
    if (!h || len > cwist_webtransport_max_datagram_size(session)) return -1;
    unsigned char pbuf[8];
    size_t prefix = h3_wt_varint_write(pbuf, h->session_id >> 2);
    return h3_send_datagram_prefixed((lsquic_conn_t *)h->conn, pbuf, prefix, data, len) == 0
               ? (ssize_t)len
               : -1;
}

/**
 * @brief Largest payload cwist_webtransport_send_datagram() accepts (stock
 *        lsquic backend).
 * @return A conservative bound derived from the 1200-byte QUIC minimum
 *         packet size, or 0 on bad arguments/invalid handle.
 */
size_t cwist_webtransport_max_datagram_size(void *session) {
    cwist_wt_handle_t *h = cwist_wt_handle_cast(session, CWIST_WT_HANDLE_SESSION);
    if (!h) return 0;
    return H3_WT_DATAGRAM_BUDGET - h3_wt_varint_len(h->session_id >> 2);
}

/**
 * @brief Close a WebTransport session (stock lsquic backend).
 * @param session Session handle (opaque cwist_wt_handle_t).
 * @param code 32-bit WebTransport application error code.
 * @param reason Human-readable reason; may be NULL.  At most 1024 bytes.
 * @retval 0 CLOSE_WEBTRANSPORT_SESSION capsule written and FIN queued.
 * @retval -1 Bad arguments, invalid handle, @p code above UINT32_MAX, an
 *         over-long reason, or a failed stream write.
 *
 * The handle stays valid until lsquic closes the CONNECT stream.
 */
int cwist_webtransport_close_session(void *session, uint64_t code, const char *reason) {
    cwist_wt_handle_t *h = cwist_wt_handle_cast(session, CWIST_WT_HANDLE_SESSION);
    if (!h || code > UINT32_MAX) return -1;
    size_t reason_len = reason ? strlen(reason) : 0;
    if (reason_len > H3_WT_MAX_CLOSE_REASON) return -1;
    unsigned char capsule[8 + 8 + 4 + H3_WT_MAX_CLOSE_REASON];
    size_t off = h3_wt_varint_write(capsule, H3_WT_CLOSE_SESSION_CAPSULE);
    off += h3_wt_varint_write(capsule + off, 4 + reason_len);
    capsule[off++] = (unsigned char)(code >> 24);
    capsule[off++] = (unsigned char)(code >> 16);
    capsule[off++] = (unsigned char)(code >> 8);
    capsule[off++] = (unsigned char)code;
    if (reason_len) memcpy(capsule + off, reason, reason_len);
    off += reason_len;
    lsquic_stream_t *s = (lsquic_stream_t *)h->ptr;
    if (lsquic_stream_write(s, capsule, off) != (ssize_t)off) return -1;
    lsquic_stream_flush(s);
    return lsquic_stream_shutdown(s, 1);
}

#else /* CWIST_WT_SESSION_API */

/**
 * @brief Send a datagram on a WebTransport session (WebTransport server
 *        build).
 * @param session Session handle (opaque cwist_wt_handle_t).
 * @return lsquic_wt_send_datagram() result, or -1 on bad arguments/invalid
 *         handle.
 */
ssize_t cwist_webtransport_send_datagram(void *session, const void *data, size_t len) {
    if (!session || !data || len == 0) return -1;
    lsquic_wt_session_t *sess = cwist_wt_handle_session(session);
    if (!sess) return -1;
    return lsquic_wt_send_datagram(sess, data, len);
}

/**
 * @brief Maximum datagram size on a WebTransport session
 *        (WebTransport server build).
 * @param session Session handle (opaque cwist_wt_handle_t).
 * @return Maximum payload size, or 0 on bad arguments/invalid handle.
 */
size_t cwist_webtransport_max_datagram_size(void *session) {
    if (!session) return 0;
    lsquic_wt_session_t *sess = cwist_wt_handle_session(session);
    if (!sess) return 0;
    return lsquic_wt_max_datagram_size(sess);
}

/**
 * @brief Close a WebTransport session with an application error code
 *        (WebTransport server build).
 * @param session Session handle (opaque cwist_wt_handle_t).
 * @param code 32-bit WebTransport application error code.
 * @param reason Human-readable reason; may be NULL.
 * @retval 0 Close frame sent.
 * @retval -1 Bad arguments or invalid handle.
 */
int cwist_webtransport_close_session(void *session, uint64_t code, const char *reason) {
    if (!session) return -1;
    lsquic_wt_session_t *sess = cwist_wt_handle_session(session);
    if (!sess) return -1;
    return lsquic_wt_close(sess, code, reason, reason ? strlen(reason) : 0);
}

#endif /* CWIST_WT_STOCK_LSQUIC */

#else /* CWIST_WEBTRANSPORT_SERVER */

/**
 * @brief Stub used when the WebTransport server is not compiled in: always -1.
 */
ssize_t cwist_webtransport_send_datagram(void *session, const void *data, size_t len) {
    (void)session;
    (void)data;
    (void)len;
    return -1;
}

/**
 * @brief Stub used when the WebTransport server is not compiled in: always 0.
 */
size_t cwist_webtransport_max_datagram_size(void *session) {
    (void)session;
    return 0;
}

/**
 * @brief Stub used when the WebTransport server is not compiled in: always -1.
 */
int cwist_webtransport_close_session(void *session, uint64_t code, const char *reason) {
    (void)session;
    (void)code;
    (void)reason;
    return -1;
}

#endif /* CWIST_WEBTRANSPORT_SERVER */

/* --- Live SSE over HTTP/3 (internal; called by src/net/http/sse.c) ------- */

static int h3_sse_kick_push(struct cwist_h3_sse_handle *h) {
    if (!h || !h->q) return -1;
    if (atomic_exchange_explicit(&h->kick_pending, 1, memory_order_acq_rel) != 0) {
        return 0;
    }
    h3_async_node *n = (h3_async_node *)cwist_alloc(sizeof(*n));
    if (!n) {
        atomic_store_explicit(&h->kick_pending, 0, memory_order_release);
        return -1;
    }
    memset(n, 0, sizeof(*n));
    n->sse_kick = cwist_h3_sse_handle_acquire(h);
    n->sse_node = true;
    cwist_gc_scope_disown(n);
    int rc = h3_async_queue_push(h->q, n);
    if (rc != 0) {
        atomic_store_explicit(&h->kick_pending, 0, memory_order_release);
    }
    return rc;
}

bool cwist_h3_sse_is_active_req(const cwist_http_request *req) {
    return h3_handler_stream(req) != NULL;
}

struct cwist_h3_sse_handle *cwist_h3_sse_open(cwist_http_request *req, bool head_only) {
    lsquic_stream_t *stream = h3_handler_stream(req);
    if (!stream) return NULL;
    h3_stream_ctx_t *st = (h3_stream_ctx_t *)lsquic_stream_get_ctx(stream);
    if (!st || st->sse_handle) return NULL;
    cwist_http3_context *h3_ctx = h3_shared_ctx(lsquic_stream_conn(stream));
    struct cwist_h3_async_queue *aq =
        h3_ctx ? (struct cwist_h3_async_queue *)h3_ctx->async_queue : NULL;
    if (!aq) return NULL;

    struct cwist_h3_sse_handle *h =
        (struct cwist_h3_sse_handle *)cwist_alloc(sizeof(*h));
    if (!h) return NULL;
    memset(h, 0, sizeof(*h));
    if (pthread_mutex_init(&h->mu, NULL) != 0) {
        cwist_free(h);
        return NULL;
    }
    atomic_init(&h->refs, 2); /* one for caller, one for st->sse_handle */
    atomic_init(&h->dead, 0);
    atomic_init(&h->kick_pending, 0);
    h->q = cwist_h3_async_queue_acquire(aq);
    h->st = st;
    h->head_only = head_only;
    cwist_gc_scope_disown(h);
    st->sse_handle = h;
    return h;
}

int cwist_h3_sse_send(struct cwist_h3_sse_handle *h, const char *data, size_t len) {
    if (!h || h->head_only) return -1;
    if (atomic_load_explicit(&h->dead, memory_order_acquire)) return -1;
    if (len > 0 && !data) return -1;

    pthread_mutex_lock(&h->mu);
    if (h->eof || atomic_load_explicit(&h->dead, memory_order_acquire)) {
        pthread_mutex_unlock(&h->mu);
        return -1;
    }
    if (len > 0) {
        if (h->buf_sent > 0) {
            size_t unread = h->buf_len - h->buf_sent;
            if (unread > 0) memmove(h->buf, h->buf + h->buf_sent, unread);
            h->buf_len = unread;
            h->buf_sent = 0;
        }
        if (len > CWIST_HTTP3_SSE_MAX_BUF || h->buf_len > CWIST_HTTP3_SSE_MAX_BUF - len) {
            pthread_mutex_unlock(&h->mu);
            return -1;
        }
        size_t need = h->buf_len + len;
        if (need > h->buf_cap) {
            size_t new_cap = h->buf_cap ? h->buf_cap : 4096;
            while (new_cap < need) new_cap *= 2;
            if (new_cap > CWIST_HTTP3_SSE_MAX_BUF) new_cap = CWIST_HTTP3_SSE_MAX_BUF;
            char *nb = (char *)cwist_realloc(h->buf, new_cap);
            if (!nb) {
                pthread_mutex_unlock(&h->mu);
                return -1;
            }
            cwist_gc_scope_disown(nb);
            h->buf = nb;
            h->buf_cap = new_cap;
        }
        memcpy(h->buf + h->buf_len, data, len);
        h->buf_len += len;
    }
    pthread_mutex_unlock(&h->mu);

    if (h3_sse_kick_push(h) != 0) {
        atomic_store_explicit(&h->dead, 1, memory_order_release);
        return -1;
    }
    return 0;
}

void cwist_h3_sse_close(struct cwist_h3_sse_handle *h) {
    if (!h) return;
    pthread_mutex_lock(&h->mu);
    h->eof = true;
    pthread_mutex_unlock(&h->mu);
    if (!atomic_load_explicit(&h->dead, memory_order_acquire)) {
        (void)h3_sse_kick_push(h);
    }
    cwist_h3_sse_handle_release(h);
}
