#ifndef CWIST_HTTP_INTERNAL_H
#define CWIST_HTTP_INTERNAL_H

#include <cwist/net/http/http.h>
#include <cwist/net/http/https.h>
#include <cwist/core/mem/arena.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/sys/err/cwist_err.h>
#include <cwist/sys/io/reactor.h>
#include <cwist/net/http/writer_fast.h>
#include <cwist/sys/platform.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef CWIST_BAREMETAL
#include <sys/uio.h>
#endif

/* Shared lookup tables and helpers defined in http.c */
extern const unsigned char cwist_http_priv_tchar_lut[256];
extern const unsigned char cwist_http_priv_field_val_lut[256];

cwist_error_t cwist_http_priv_sstring_assign_arena(cwist_sstring *str, cwist_arena_t *arena,
                                                   const char *data, size_t len);
cwist_error_t cwist_http_priv_header_add_ex_len(cwist_http_header_node **head,
                                                cwist_arena_t *arena, const char *key,
                                                size_t key_len, const char *value,
                                                size_t value_len);

#ifndef CWIST_PLATFORM_NO_SOCKETS

/* Worker descriptor shared between http_pool.c and http_async.c */
typedef struct {
    pthread_t thread;
    cwist_reactor_t *reactor;
    uint32_t worker_id;
    /* Idle keep-alive sweep: the timer and the list run on the reactor
     * thread; reap_incoming is the lock-free handoff stack the acceptor
     * pushes new connections onto before their first arm. */
    cwist_reactor_timer_t reap_timer;
    cwist_http_async_conn_t *reap_head;
    _Atomic(cwist_http_async_conn_t *) reap_incoming;
} cwist_http_priv_worker_t;

#define CWIST_RX_PBUF_BORROWED  (1u << 0)
#define CWIST_RX_PBUF_SKIP_ONCE (1u << 1)
#define CWIST_RX_PBUF_MULTISHOT (1u << 2)
#define CWIST_RX_PBUF_MSHOT_ST_SHIFT 3u
#define CWIST_RX_PBUF_MSHOT_ST_MASK  (0x7u << CWIST_RX_PBUF_MSHOT_ST_SHIFT)
#define CWIST_RX_PBUF_MSHOT_ST_NONE        0u
#define CWIST_RX_PBUF_MSHOT_ST_CLOSING     1u
#define CWIST_RX_PBUF_MSHOT_ST_DETACH      2u
#define CWIST_RX_PBUF_MSHOT_ST_DETACH_HELD 3u
#define CWIST_RX_PBUF_MSHOT_ST_DEFER       4u
#define CWIST_RX_PBUF_MSHOT_ST_RESUME      5u
/* Reuse tls_wait on cleartext connections (!conn->https_conn) to preserve
 * cwist_http_async_conn_t ABI layout unchanged. */
#define HTTP_CONN_PBUF_IS_BORROWED(c)                                                              \
    (!(c)->https_conn && (((c)->tls_wait & CWIST_RX_PBUF_BORROWED) != 0))
#define HTTP_CONN_PBUF_SET_BORROWED(c)                                                             \
    do {                                                                                           \
        if (!(c)->https_conn) (c)->tls_wait |= CWIST_RX_PBUF_BORROWED;                             \
    } while (0)
#define HTTP_CONN_PBUF_CLR_BORROWED(c)                                                             \
    do {                                                                                           \
        if (!(c)->https_conn) (c)->tls_wait &= (uint8_t)~CWIST_RX_PBUF_BORROWED;                   \
    } while (0)
#define HTTP_CONN_PBUF_IS_SKIP_ONCE(c)                                                             \
    (!(c)->https_conn && (((c)->tls_wait & CWIST_RX_PBUF_SKIP_ONCE) != 0))
#define HTTP_CONN_PBUF_SET_SKIP_ONCE(c)                                                            \
    do {                                                                                           \
        if (!(c)->https_conn) (c)->tls_wait |= CWIST_RX_PBUF_SKIP_ONCE;                            \
    } while (0)
#define HTTP_CONN_PBUF_CLR_SKIP_ONCE(c)                                                            \
    do {                                                                                           \
        if (!(c)->https_conn) (c)->tls_wait &= (uint8_t)~CWIST_RX_PBUF_SKIP_ONCE;                  \
    } while (0)
#define HTTP_CONN_PBUF_IS_MULTISHOT(c)                                                             \
    (!(c)->https_conn && (((c)->tls_wait & CWIST_RX_PBUF_MULTISHOT) != 0))
#define HTTP_CONN_PBUF_SET_MULTISHOT(c)                                                            \
    do {                                                                                           \
        if (!(c)->https_conn) (c)->tls_wait |= CWIST_RX_PBUF_MULTISHOT;                            \
    } while (0)
#define HTTP_CONN_PBUF_CLR_MULTISHOT(c)                                                            \
    do {                                                                                           \
        if (!(c)->https_conn) (c)->tls_wait &= (uint8_t)~CWIST_RX_PBUF_MULTISHOT;                  \
    } while (0)
#define HTTP_CONN_PBUF_MSHOT_ST(c)                                                                 \
    ((c)->https_conn ? CWIST_RX_PBUF_MSHOT_ST_NONE                                                 \
                     : (uint8_t)(((c)->tls_wait & CWIST_RX_PBUF_MSHOT_ST_MASK) >>                  \
                                 CWIST_RX_PBUF_MSHOT_ST_SHIFT))
#define HTTP_CONN_PBUF_SET_MSHOT_ST(c, st)                                                         \
    do {                                                                                           \
        if (!(c)->https_conn) {                                                                    \
            (c)->tls_wait = (uint8_t)(((c)->tls_wait & (uint8_t)~CWIST_RX_PBUF_MSHOT_ST_MASK) |    \
                                      (((uint8_t)(st) << CWIST_RX_PBUF_MSHOT_ST_SHIFT) &           \
                                       CWIST_RX_PBUF_MSHOT_ST_MASK));                              \
        }                                                                                          \
    } while (0)

/* Non-blocking request assembly state shared between http_async.c and http_parse.c */
typedef struct http_nb_state {
    const cwist_http_async_conn_t *conn;
    struct http_nb_state *next;
    cwist_http_request *req; /* Parsed header block; NULL while it is incomplete. */
    size_t header_len;       /* Bytes of the parsed header block at the stash head. */
    uint32_t start_sec;      /* Turn that first saw bytes of this request. */
    /* Unfinished header block (#1590): bytes [0, hdr_scanned) were already
     * searched for the terminator and bare LFs, and the empty lines before
     * the request-line end at hdr_lead, so the next turn resumes there. */
    size_t hdr_lead;
    size_t hdr_scanned;
    bool body_started;       /* Body progress window below is running. */
    uint32_t window_sec;     /* Start of the current body progress window. */
    uint64_t window_base;    /* Body bytes received when the window started. */
    uint64_t body_seen;      /* Chunked bytes already consumed out of the stash. */
    /* Chunked decode. */
    cwist_sstring *assembled;
    size_t rem; /* Data bytes left in the current chunk. */
    bool need_crlf;
    bool in_trailers;     /* Bytes after the 0-size line are trailers, not framing. */
    size_t trailer_bytes; /* Validated trailer bytes already compacted out. */
} cwist_http_priv_nb_state_t;

/* Idle-keep-alive shrink floor for the rbuf/obuf stashes at rearm: an idle
 * connection holds ~KB, not 32 KB, while the grow-on-demand paths restore
 * capacity on the next busy turn. Must satisfy CWIST_RX_REARM_MIN_AVAIL so
 * the RECV-first arm stays available. */
#define CWIST_ASYNC_STASH_IDLE 4096
#define CWIST_ASYNC_TLS_STASH_IDLE 1024

/* Shared pool state defined in http_pool.c */
extern size_t cwist_http_priv_rr_index;
extern long cwist_http_priv_thread_count;
extern cwist_http_priv_worker_t *cwist_http_priv_workers;
extern _Atomic uint32_t *cwist_http_priv_worker_loads;
extern _Atomic long cwist_http_priv_inflight;
extern _Atomic bool cwist_http_priv_pool_stopping;
extern _Atomic long *cwist_http_priv_continuation_shed_ptr;
extern const char cwist_http_priv_http_503[];
extern const size_t cwist_http_priv_http_503_len;

long cwist_http_priv_inflight_limit(void);

/* Shared async/reap/nb_state helpers defined in http_async.c */
uint32_t cwist_http_priv_keep_alive_timeout_sec(void);
void cwist_http_priv_reap_sweep_cb(void *ctx);
uint64_t cwist_http_priv_reap_interval_us(void);
void cwist_http_priv_reap_teardown(cwist_http_priv_worker_t *w);
int cwist_http_priv_async_tls_pending(const cwist_https_connection *https);
cwist_http_priv_nb_state_t *cwist_http_priv_nb_state_take(const cwist_http_async_conn_t *conn);
void cwist_http_priv_nb_state_put(cwist_http_priv_nb_state_t *st);
void cwist_http_priv_nb_state_free(cwist_http_priv_nb_state_t *st);
cwist_http_priv_nb_state_t *cwist_http_priv_nb_state_new(const cwist_http_async_conn_t *conn,
                                                         uint32_t now_sec);
bool cwist_http_priv_nb_body_progress(cwist_http_priv_nb_state_t *st, uint64_t body_seen,
                                      uint32_t now_sec);
cwist_recv_status_t cwist_http_priv_nb_receive_timeout(cwist_http_async_conn_t *conn,
                                                       cwist_http_priv_nb_state_t *st,
                                                       cwist_http_parse_error_t *err_out);
void cwist_http_priv_rx_recv_cb(void *conn_ptr, int res);
void cwist_http_priv_rx_pbuf_cb(void *conn_ptr, int res, char *pbuf, uint16_t bid, bool has_buf);
void cwist_http_priv_rx_pbuf_mshot_cb(void *conn_ptr, int res, char *pbuf, uint16_t bid,
                                      bool has_buf, bool has_more);
void cwist_http_priv_async_close(int client_fd, cwist_http_async_conn_t *conn);

/* Shared write helpers defined in http.c */
int cwist_http_priv_async_write_raw(cwist_http_async_conn_t *conn, int client_fd, const void *data,
                                    size_t len);
cwist_write_status_t cwist_http_priv_async_write_speculative(cwist_http_async_conn_t *conn,
                                                             struct iovec *iov, int iov_cnt,
                                                             int flags, size_t *sent);
void cwist_http_priv_send_100_continue(int fd);

/* Shared stash growth helper defined in http_parse.c */
bool cwist_http_priv_async_stash_grow(cwist_http_async_conn_t *conn, size_t need);

/* Targeted single-op RX SQE cancel defined in src/sys/io/reactor.c */
#ifdef __linux__
int cwist_reactor_rx_cancel_conn(cwist_reactor_t *reactor, void *conn);
#else
static inline int cwist_reactor_rx_cancel_conn(cwist_reactor_t *reactor, void *conn) {
    (void)reactor;
    (void)conn;
    return 0;
}
#endif

#endif /* !CWIST_PLATFORM_NO_SOCKETS */

#endif /* CWIST_HTTP_INTERNAL_H */
