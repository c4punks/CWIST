/**
 * @file http3_internal.h
 * @brief Internal shared types, macros, and cross-TU helpers for HTTP/3 server.
 */

#ifndef CWIST_HTTP3_INTERNAL_H
#define CWIST_HTTP3_INTERNAL_H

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
/* Shared internal types                                              */
/* ------------------------------------------------------------------ */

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


typedef struct h3_early_ssl {
    SSL *ssl;
    lsquic_engine_t *engine;
    int done;
    int tls_group;
    struct h3_early_ssl *prev, *next;
} h3_early_ssl_t;

extern char cwist_h3_priv_early_done_marker;
#define H3_EARLY_DONE ((void *)&cwist_h3_priv_early_done_marker)
#define H3_CONN_BODY_BUDGET ((size_t)32 * 1024 * 1024)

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


#endif /* CWIST_WEBTRANSPORT_SERVER */


/* ------------------------------------------------------------------ */
/* Cross-TU helpers: http3_early_dgram.c                              */
/* ------------------------------------------------------------------ */

extern pthread_mutex_t cwist_h3_priv_early_lock;
extern int cwist_h3_priv_early_ex_idx;
extern pthread_once_t cwist_h3_priv_early_once;

size_t cwist_h3_priv_reg_bucket(const lsquic_conn_t *conn);
pthread_mutex_t *cwist_h3_priv_reg_lock_for(size_t bucket);
void cwist_h3_priv_reg_add(h3_conn_ctx_t *cc);
void cwist_h3_priv_reg_remove(h3_conn_ctx_t *cc);
h3_conn_ctx_t *cwist_h3_priv_reg_find_locked(const lsquic_conn_t *conn, size_t bucket);

h3_dgram_node_t *cwist_h3_priv_dgram_node_new_prefixed(const void *prefix, size_t prefix_len,
                                                       const void *data, size_t len);
void cwist_h3_priv_dgram_free_list(h3_dgram_node_t *n);
void cwist_h3_priv_dgram_unaccount_locked(h3_conn_ctx_t *cc, const h3_dgram_node_t *n);
bool cwist_h3_priv_dgram_room_locked(const h3_conn_ctx_t *cc, size_t len);
void cwist_h3_priv_dgram_append_locked(h3_conn_ctx_t *cc, h3_dgram_node_t **head,
                                       h3_dgram_node_t **tail, h3_dgram_node_t *node);
void cwist_h3_priv_dgram_kick(h3_conn_ctx_t *cc);

void cwist_h3_priv_early_note_fail(lsquic_conn_t *conn);
void cwist_h3_priv_early_clear_fail(lsquic_conn_t *conn);
void cwist_h3_priv_early_clear_engine(lsquic_engine_t *engine);
void cwist_h3_priv_early_ex_init(void);
void cwist_h3_priv_early_forget(SSL *ssl, bool done);
void cwist_h3_priv_early_note(SSL *ssl, lsquic_conn_t *conn);
bool cwist_h3_priv_early_claim(lsquic_conn_t *conn, bool *out_done, int *out_group);

bool cwist_h3_priv_body_charge(h3_stream_ctx_t *st, size_t n);
void cwist_h3_priv_body_release(h3_stream_ctx_t *st);

int cwist_h3_priv_send_datagram_prefixed(lsquic_conn_t *c, const void *prefix, size_t prefix_len,
                                         const void *data, size_t len);

/* ------------------------------------------------------------------ */
/* Cross-TU helpers: http3_wt.c                                       */
/* ------------------------------------------------------------------ */

#ifdef CWIST_WEBTRANSPORT_SERVER
void cwist_h3_priv_wt_handle_free(cwist_wt_handle_t *handle);
#endif

#ifdef CWIST_WT_STOCK_LSQUIC
void cwist_h3_priv_wt_unlink_session(cwist_wt_handle_t *session);
void cwist_h3_priv_wt_open_session(lsquic_stream_t *stream, h3_stream_ctx_t *st,
                                   cwist_http3_context *h3_ctx);
void cwist_h3_priv_wt_session_on_read(lsquic_stream_t *stream);
bool cwist_h3_priv_wt_adopt_stream(lsquic_stream_t *stream, h3_stream_ctx_t *st);
void cwist_h3_priv_wt_stream_on_read(lsquic_stream_t *stream, h3_stream_ctx_t *st);
bool cwist_h3_priv_wt_datagram_payload(lsquic_conn_t *conn, const void *buf, size_t len,
                                       const void **payload, size_t *payload_len);
#endif

#ifdef CWIST_WT_SESSION_API
void cwist_h3_priv_wt_session_accept(lsquic_stream_t *stream, h3_stream_ctx_t *st);
#endif

/* ------------------------------------------------------------------ */
/* Cross-TU helpers: http3_tls.c                                      */
/* ------------------------------------------------------------------ */

SSL_CTX *cwist_h3_priv_get_ssl_ctx(void *peer_ctx, const struct sockaddr *local);
int cwist_h3_priv_alpn_select_cb(SSL *ssl, const uint8_t **out, uint8_t *outlen,
                                 const uint8_t *in, unsigned inlen, void *arg);
void cwist_h3_priv_engine_graceful_stop(cwist_http3_context *ctx);

/* ------------------------------------------------------------------ */
/* Cross-TU helpers: http3.c                                          */
/* ------------------------------------------------------------------ */

extern _Thread_local const cwist_http_request *cwist_h3_priv_handler_req;
extern _Thread_local lsquic_stream_t *cwist_h3_priv_handler_stream;

h3_async_node *cwist_h3_priv_async_node_new(void);
int cwist_h3_priv_async_queue_push(struct cwist_h3_async_queue *q, h3_async_node *n);
void cwist_h3_priv_hset_sweep(cwist_http3_context *ctx);
void cwist_h3_priv_json_error(cwist_http_response *res, int status, const char *body_json);
bool cwist_h3_priv_authority_matches(const char *a, size_t a_len, const char *b, size_t b_len,
                                     uint16_t default_port);

#ifdef CWIST_WT_SESSION_API
int cwist_h3_priv_dgc_send_locked(h3_conn_ctx_t *cc, const void *prefix, size_t prefix_len,
                                  const void *data, size_t len, bool local);
#endif

#endif /* CWIST_HTTP3_INTERNAL_H */
