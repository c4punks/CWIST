/**
 * @file http3_early_dgram.c
 * @brief HTTP/3 connection registry, datagram queues, 0-RTT tracking, and body budget.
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
#include "http3_internal.h"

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
 * and the engine thread arms lsquic (cwist_h3_priv_dgram_kick()). A freed connection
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

size_t cwist_h3_priv_reg_bucket(const lsquic_conn_t *conn) {
    uint64_t h = (uint64_t)((uintptr_t)conn >> 4) * UINT64_C(0x9E3779B97F4A7C15);
    return (size_t)(h >> 54) & (H3_REG_BUCKETS - 1);
}

pthread_mutex_t *cwist_h3_priv_reg_lock_for(size_t bucket) {
    pthread_once(&g_h3_reg_once, h3_reg_init);
    return &g_h3_reg_lock[bucket & (H3_REG_STRIPES - 1)];
}

void cwist_h3_priv_reg_add(h3_conn_ctx_t *cc) {
    size_t b = cwist_h3_priv_reg_bucket(cc->conn);
    pthread_mutex_t *lk = cwist_h3_priv_reg_lock_for(b);
    pthread_mutex_lock(lk);
    cc->reg_next = g_h3_reg[b];
    g_h3_reg[b] = cc;
    pthread_mutex_unlock(lk);
}

void cwist_h3_priv_reg_remove(h3_conn_ctx_t *cc) {
    size_t b = cwist_h3_priv_reg_bucket(cc->conn);
    pthread_mutex_t *lk = cwist_h3_priv_reg_lock_for(b);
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
h3_conn_ctx_t *cwist_h3_priv_reg_find_locked(const lsquic_conn_t *conn, size_t bucket) {
    for (h3_conn_ctx_t *cc = g_h3_reg[bucket]; cc; cc = cc->reg_next) {
        if (cc->conn == conn) return cc;
    }
    return NULL;
}

/* Copy optional @p prefix followed by @p data into a single-allocation queue
 * node (raw malloc: nodes are queued by any thread and freed on the engine
 * thread, so no cwist_alloc scope owns them). */
h3_dgram_node_t *cwist_h3_priv_dgram_node_new_prefixed(const void *prefix, size_t prefix_len,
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
void cwist_h3_priv_dgram_free_list(h3_dgram_node_t *n) {
    while (n) {
        h3_dgram_node_t *next = n->next;
        free(n);
        n = next;
    }
}

/* Take @p n off the queue accounting; dgram_lock held. */
void cwist_h3_priv_dgram_unaccount_locked(h3_conn_ctx_t *cc, const h3_dgram_node_t *n) {
    cc->dgram_count--;
    cc->dgram_bytes -= n->len;
}

bool cwist_h3_priv_dgram_room_locked(const h3_conn_ctx_t *cc, size_t len) {
    return cc->dgram_count < H3_DGRAM_QUEUE_MAX && len <= H3_DGRAM_QUEUE_BYTES - cc->dgram_bytes;
}

void cwist_h3_priv_dgram_append_locked(h3_conn_ctx_t *cc, h3_dgram_node_t **head,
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
void cwist_h3_priv_dgram_kick(h3_conn_ctx_t *cc) {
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
                cwist_h3_priv_dgram_unaccount_locked(cc, n);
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
    cwist_h3_priv_dgram_free_list(drop);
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

typedef struct h3_early_fail_engine {
    lsquic_engine_t *engine;
    unsigned int pending;
} h3_early_fail_engine_t;

typedef struct h3_early_fail_recent {
    lsquic_engine_t *engine;
    lsquic_conn_t *conn;
} h3_early_fail_recent_t;

#define H3_EARLY_FAIL_SLOTS 64
pthread_mutex_t cwist_h3_priv_early_lock = PTHREAD_MUTEX_INITIALIZER;
static h3_early_ssl_t *g_h3_early_head;
static _Atomic size_t g_h3_early_count;
static h3_early_fail_engine_t g_h3_early_fail_engines[H3_EARLY_FAIL_SLOTS];
static h3_early_fail_recent_t g_h3_early_fail_recent[H3_EARLY_FAIL_SLOTS];
static size_t g_h3_early_fail_recent_next;
static _Atomic size_t g_h3_early_fail_pending_total;
static _Atomic unsigned int g_h3_early_fail_overflow;
static _Atomic int g_h3_early_ex_fail;
int cwist_h3_priv_early_ex_idx = -1;
pthread_once_t cwist_h3_priv_early_once = PTHREAD_ONCE_INIT;
/* Ex-data value of an SSL whose handshake completed before its connection
 * had a context: BoringSSL still reports SSL_in_early_data() in the info
 * callbacks right after SSL_CB_HANDSHAKE_DONE, which must not park it. */
char cwist_h3_priv_early_done_marker;

/* Record a mini-connection tracking failure (OOM or SSL_set_ex_data failure).
 * Keyed by engine rather than conn pointer because lsquic promotes mini
 * connections to full connections at a different address before on_new_conn;
 * a circular dedup ring prevents repeated info callbacks on the same mini
 * connection from inflating the pending count without leaking slots. */
void cwist_h3_priv_early_note_fail(lsquic_conn_t *conn) {
    lsquic_engine_t *engine = conn ? lsquic_conn_get_engine(conn) : NULL;
    if (!engine) {
        atomic_fetch_add_explicit(&g_h3_early_fail_overflow, 1, memory_order_release);
        return;
    }
    pthread_mutex_lock(&cwist_h3_priv_early_lock);
    for (size_t i = 0; i < H3_EARLY_FAIL_SLOTS; i++) {
        if (g_h3_early_fail_recent[i].engine == engine &&
            g_h3_early_fail_recent[i].conn == conn) {
            pthread_mutex_unlock(&cwist_h3_priv_early_lock);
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
            pthread_mutex_unlock(&cwist_h3_priv_early_lock);
            return;
        }
        if (empty == H3_EARLY_FAIL_SLOTS && !g_h3_early_fail_engines[i].engine) empty = i;
    }
    if (empty < H3_EARLY_FAIL_SLOTS) {
        g_h3_early_fail_engines[empty].engine = engine;
        g_h3_early_fail_engines[empty].pending = 1;
        atomic_fetch_add_explicit(&g_h3_early_fail_pending_total, 1, memory_order_release);
        pthread_mutex_unlock(&cwist_h3_priv_early_lock);
        return;
    }
    pthread_mutex_unlock(&cwist_h3_priv_early_lock);
    atomic_fetch_add_explicit(&g_h3_early_fail_overflow, 1, memory_order_release);
}

void cwist_h3_priv_early_clear_fail(lsquic_conn_t *conn) {
    if (!conn || atomic_load_explicit(&g_h3_early_fail_pending_total, memory_order_acquire) == 0)
        return;
    pthread_mutex_lock(&cwist_h3_priv_early_lock);
    for (size_t i = 0; i < H3_EARLY_FAIL_SLOTS; i++) {
        if (g_h3_early_fail_recent[i].conn == conn) {
            g_h3_early_fail_recent[i].engine = NULL;
            g_h3_early_fail_recent[i].conn = NULL;
        }
    }
    pthread_mutex_unlock(&cwist_h3_priv_early_lock);
}

void cwist_h3_priv_early_clear_engine(lsquic_engine_t *engine) {
    if (!engine) return;
    pthread_mutex_lock(&cwist_h3_priv_early_lock);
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
    pthread_mutex_unlock(&cwist_h3_priv_early_lock);
}

static bool h3_early_consume_fail(lsquic_conn_t *conn) {
    lsquic_engine_t *engine = conn ? lsquic_conn_get_engine(conn) : NULL;
    if (engine && atomic_load_explicit(&g_h3_early_fail_pending_total, memory_order_acquire) > 0) {
        bool found = false;
        pthread_mutex_lock(&cwist_h3_priv_early_lock);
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
        pthread_mutex_unlock(&cwist_h3_priv_early_lock);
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
    pthread_mutex_lock(&cwist_h3_priv_early_lock);
    h3_early_unlink_locked(e);
    pthread_mutex_unlock(&cwist_h3_priv_early_lock);
    cwist_free(e);
}

void cwist_h3_priv_early_ex_init(void) {
    cwist_h3_priv_early_ex_idx = SSL_get_ex_new_index(0, NULL, NULL, NULL, h3_early_ex_free);
    if (cwist_h3_priv_early_ex_idx < 0)
        atomic_store_explicit(&g_h3_early_ex_fail, 1, memory_order_release);
}

/* Drop @p ssl's entry, if it has one; with @p done, also mark the SSL so
 * that cwist_h3_priv_early_note() never parks it again. */
void cwist_h3_priv_early_forget(SSL *ssl, bool done) {
    pthread_once(&cwist_h3_priv_early_once, cwist_h3_priv_early_ex_init);
    if (cwist_h3_priv_early_ex_idx < 0) return;
    void *v = SSL_get_ex_data(ssl, cwist_h3_priv_early_ex_idx);
    if (v == H3_EARLY_DONE) return;
    if (done || v) SSL_set_ex_data(ssl, cwist_h3_priv_early_ex_idx, done ? H3_EARLY_DONE : NULL);
    h3_early_ssl_t *e = (h3_early_ssl_t *)v;
    if (!e) return;
    pthread_mutex_lock(&cwist_h3_priv_early_lock);
    h3_early_unlink_locked(e);
    pthread_mutex_unlock(&cwist_h3_priv_early_lock);
    cwist_free(e);
}

/* Info callback, engine thread: @p ssl is in early data. Mark its
 * connection, or park the SSL until its connection gets a context. */
void cwist_h3_priv_early_note(SSL *ssl, lsquic_conn_t *conn) {
    h3_conn_ctx_t *cc = (h3_conn_ctx_t *)lsquic_conn_get_ctx(conn);
    if (cc) {
        if (!cc->tls_done) cc->tls_early = 1;
        return;
    }
    pthread_once(&cwist_h3_priv_early_once, cwist_h3_priv_early_ex_init);
    if (cwist_h3_priv_early_ex_idx < 0) {
        atomic_store_explicit(&g_h3_early_ex_fail, 1, memory_order_release);
        return;
    }
    if (SSL_get_ex_data(ssl, cwist_h3_priv_early_ex_idx)) return;
    h3_early_ssl_t *e = (h3_early_ssl_t *)cwist_alloc(sizeof(*e));
    if (!e) {
        cwist_h3_priv_early_note_fail(conn);
        return;
    }
    cwist_gc_scope_disown(e);
    e->ssl = ssl;
    e->engine = lsquic_conn_get_engine(conn);
    e->done = 0;
    e->tls_group = 0;
    e->prev = NULL;
    if (SSL_set_ex_data(ssl, cwist_h3_priv_early_ex_idx, e) != 1) {
        cwist_h3_priv_early_note_fail(conn);
        cwist_free(e);
        return;
    }
    pthread_mutex_lock(&cwist_h3_priv_early_lock);
    e->next = g_h3_early_head;
    if (e->next) e->next->prev = e;
    g_h3_early_head = e;
    atomic_fetch_add_explicit(&g_h3_early_count, 1, memory_order_relaxed);
    pthread_mutex_unlock(&cwist_h3_priv_early_lock);
}

/* on_new_conn, engine thread: whether @p conn's SSL was parked as being in
 * early data (and take it off the list). If SSL_CB_HANDSHAKE_DONE already
 * fired for the parked entry, sets *out_done = true and *out_group to the
 * negotiated key-exchange group. */
bool cwist_h3_priv_early_claim(lsquic_conn_t *conn, bool *out_done, int *out_group) {
    if (out_done) *out_done = false;
    if (out_group) *out_group = 0;
    if (atomic_load_explicit(&g_h3_early_ex_fail, memory_order_acquire) != 0) return true;
    if (atomic_load_explicit(&g_h3_early_count, memory_order_relaxed) != 0) {
        lsquic_engine_t *engine = lsquic_conn_get_engine(conn);
        SSL *found = NULL;
        bool done = false;
        int group = 0;
        pthread_mutex_lock(&cwist_h3_priv_early_lock);
        for (h3_early_ssl_t *e = g_h3_early_head; e; e = e->next) {
            if (e->engine == engine && lsquic_ssl_to_conn(e->ssl) == conn) {
                found = e->ssl;
                done = (e->done != 0);
                group = e->tls_group;
                break;
            }
        }
        pthread_mutex_unlock(&cwist_h3_priv_early_lock);
        if (found) {
            cwist_h3_priv_early_forget(found, done);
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


/* Charge @p n more buffered bytes of @p st to its connection's budget.
 * @return false (nothing charged) when that would exceed the budget. */
bool cwist_h3_priv_body_charge(h3_stream_ctx_t *st, size_t n) {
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
void cwist_h3_priv_body_release(h3_stream_ctx_t *st) {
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
    int routed = cwist_h3_priv_dgc_send_locked(cc, prefix, prefix_len, data, len, true);
    if (routed != 1) {
        pthread_mutex_unlock(&cc->dgram_lock);
        return routed; /* 0 queued on the channel, -1 refused */
    }
#endif
    if (!cwist_h3_priv_dgram_room_locked(cc, total)) {
        pthread_mutex_unlock(&cc->dgram_lock);
        return -1;
    }
    size_t previous_min = lsquic_conn_get_min_datagram_size(c);
    bool raise_min = total > previous_min;
    if (raise_min && lsquic_conn_set_min_datagram_size(c, total) != 0) {
        pthread_mutex_unlock(&cc->dgram_lock);
        return -1;
    }
    h3_dgram_node_t *node = cwist_h3_priv_dgram_node_new_prefixed(prefix, prefix_len, data, len);
    if (!node) {
        if (raise_min) lsquic_conn_set_min_datagram_size(c, previous_min);
        pthread_mutex_unlock(&cc->dgram_lock);
        return -1;
    }
    cwist_h3_priv_dgram_append_locked(cc, &cc->dgram_head, &cc->dgram_tail, node);
    pthread_mutex_unlock(&cc->dgram_lock);
    lsquic_conn_want_datagram_write(c, 1);
    return 0;
}

/**
 * @brief Queue an outgoing H3 datagram from a thread other than the
 *        connection's engine thread. The caller holds the registry stripe
 *        lock, which keeps @p cc alive. No lsquic call is made here: the
 *        engine thread is woken through its async queue and arms lsquic in
 *        cwist_h3_priv_dgram_kick().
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
    rc = cwist_h3_priv_dgc_send_locked(cc, prefix, prefix_len, data, len, false);
#endif
    if (rc == 1) {
        rc = -1;
        if (cwist_h3_priv_dgram_room_locked(cc, total)) {
            h3_dgram_node_t *node = cwist_h3_priv_dgram_node_new_prefixed(prefix, prefix_len, data, len);
            if (node) {
                node->unchecked = 1;
                cwist_h3_priv_dgram_append_locked(cc, &cc->dgram_head, &cc->dgram_tail, node);
                rc = 0;
            }
        }
    }
    if (rc == 0 && !cc->dgram_kick) {
        kick = cwist_h3_priv_async_node_new();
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
    if (kick) cwist_h3_priv_async_queue_push(aq, kick);
    return rc;
}

int cwist_h3_priv_send_datagram_prefixed(lsquic_conn_t *c, const void *prefix, size_t prefix_len,
                                     const void *data, size_t len) {
    if (!c || !data || len == 0 || len > SIZE_MAX - prefix_len) return -1;

    size_t b = cwist_h3_priv_reg_bucket(c);
    pthread_mutex_t *lk = cwist_h3_priv_reg_lock_for(b);
    pthread_mutex_lock(lk);
    h3_conn_ctx_t *cc = cwist_h3_priv_reg_find_locked(c, b);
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
    return cwist_h3_priv_send_datagram_prefixed((lsquic_conn_t *)conn, NULL, 0, data, len);
}

