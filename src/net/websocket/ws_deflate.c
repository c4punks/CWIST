#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/**
 * @file ws_deflate.c
 * @brief RFC 7692 permessage-deflate negotiation and zlib codec for CWIST.
 */

#include "ws_deflate.h"

#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/net/http/http.h>

#include <ctype.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <zlib.h>

/* Every negotiation forces no_context_takeover both ways, so no zlib state
 * survives a message: the streams live in a process-wide pool and a
 * connection only borrows one for the length of one message (#1587). An idle
 * connection holds no zlib memory. */
struct ws_deflate {
    int server_window_bits; /* our compressor window */
    int client_window_bits; /* our decompressor window */
    bool frag_compressed;
};

/* ------------------------------------------------------------------ */
/* Knobs                                                              */
/* ------------------------------------------------------------------ */

static bool ws_env_false(const char *v) {
    return strcmp(v, "0") == 0 || strcasecmp(v, "false") == 0 || strcasecmp(v, "off") == 0 ||
           strcasecmp(v, "no") == 0;
}

bool ws_deflate_globally_enabled(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *env = getenv("CWIST_WS_DEFLATE");
        v = (env && *env && ws_env_false(env)) ? 0 : 1;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return v == 1;
}

/* Messages shorter than this go out uncompressed (RSV1 clear), which RFC
 * 7692 section 6 allows per message: DEFLATE rarely shrinks them. */
#define WS_DEFLATE_MIN_BYTES_DEFAULT 128

size_t ws_deflate_min_bytes(void) {
    static _Atomic long long cached = -1;
    long long v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        v = WS_DEFLATE_MIN_BYTES_DEFAULT;
        const char *env = getenv("CWIST_WS_DEFLATE_MIN_BYTES");
        if (env && *env) {
            char *end = NULL;
            long long parsed = strtoll(env, &end, 10);
            if (end != env && *end == '\0' && parsed >= 0) v = parsed;
        }
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return (size_t)v;
}

/* ------------------------------------------------------------------ */
/* Negotiation                                                        */
/* ------------------------------------------------------------------ */

static bool ws_ci_eq(const char *a, size_t alen, const char *b) {
    size_t blen = strlen(b);
    return alen == blen && strncasecmp(a, b, alen) == 0;
}

static void ws_trim(const char **s, size_t *len) {
    while (*len > 0 && (**s == ' ' || **s == '\t')) {
        (*s)++;
        (*len)--;
    }
    while (*len > 0 && ((*s)[*len - 1] == ' ' || (*s)[*len - 1] == '\t')) (*len)--;
}

/* Parse a decimal 8..15 window-bits value from a (possibly quoted) param
 * value. RFC 7692 sections 7.1.2.1 and 7.1.2.2 define the value as a decimal
 * integer without leading zeroes, so "09" or "08" is invalid and the offer is
 * declined (section 7). */
static bool ws_parse_bits(const char *v, size_t vlen, int *out) {
    if (vlen >= 2 && v[0] == '"' && v[vlen - 1] == '"') {
        v++;
        vlen -= 2;
    }
    if (vlen == 0 || vlen > 2 || v[0] == '0') return false;
    int n = 0;
    for (size_t i = 0; i < vlen; i++) {
        if (v[i] < '0' || v[i] > '9') return false;
        n = n * 10 + (v[i] - '0');
    }
    if (n < 8 || n > 15) return false;
    *out = n;
    return true;
}

/* Find @p delim in [p, end) outside double-quoted strings (RFC 6455 section 9.1). */
static const char *ws_find_unquoted(const char *p, const char *end, char delim) {
    bool in_quote = false;
    bool escaped = false;
    for (; p < end; p++) {
        if (in_quote) {
            if (escaped) {
                escaped = false;
            } else if (*p == '\\') {
                escaped = true;
            } else if (*p == '"') {
                in_quote = false;
            }
        } else {
            if (*p == '"') {
                in_quote = true;
            } else if (*p == delim) {
                return p;
            }
        }
    }
    return NULL;
}

/* Try to accept one permessage-deflate offer (already trimmed). */
static bool ws_deflate_try_offer(const char *offer, size_t olen, ws_deflate_negotiation *out) {
    const char *end = offer + olen;
    const char *semi = ws_find_unquoted(offer, end, ';');
    size_t name_len = semi ? (size_t)(semi - offer) : olen;
    const char *name = offer;
    ws_trim(&name, &name_len);
    if (!ws_ci_eq(name, name_len, "permessage-deflate")) return false;

    bool have_server_bits = false, have_client_bits = false;
    bool have_server_nct = false, have_client_nct = false;
    int server_bits = 15, client_bits = 15;

    const char *p = semi ? semi + 1 : NULL;
    while (p && p < end) {
        const char *next = ws_find_unquoted(p, end, ';');
        const char *pe = next ? next : end;
        const char *eq = memchr(p, '=', (size_t)(pe - p));
        const char *pn = p;
        size_t pn_len = eq ? (size_t)(eq - p) : (size_t)(pe - p);
        ws_trim(&pn, &pn_len);
        if (pn_len == 0) return false;
        if (eq) {
            const char *pv = eq + 1;
            size_t pv_len = (size_t)(pe - pv);
            ws_trim(&pv, &pv_len);
            int bits = 0;
            if (ws_ci_eq(pn, pn_len, "server_max_window_bits")) {
                if (have_server_bits || !ws_parse_bits(pv, pv_len, &bits)) return false;
                have_server_bits = true;
                server_bits = bits;
            } else if (ws_ci_eq(pn, pn_len, "client_max_window_bits")) {
                if (have_client_bits || !ws_parse_bits(pv, pv_len, &bits)) return false;
                have_client_bits = true;
                client_bits = bits;
            } else {
                return false; /* unknown parameter */
            }
        } else {
            if (ws_ci_eq(pn, pn_len, "server_no_context_takeover")) {
                if (have_server_nct) return false;
                have_server_nct = true;
            } else if (ws_ci_eq(pn, pn_len, "client_no_context_takeover")) {
                if (have_client_nct) return false;
                have_client_nct = true;
            } else if (ws_ci_eq(pn, pn_len, "client_max_window_bits")) {
                if (have_client_bits) return false;
                have_client_bits = true;
                client_bits = 15;
            } else {
                return false;
            }
        }
        p = next ? next + 1 : NULL;
    }

    /* zlib cannot produce a raw DEFLATE stream with a window smaller than 9,
     * so an offer that requires server_max_window_bits=8 is declined. Inflate
     * handles 8..15; if the client insists on too small a receive window we
     * also decline. */
    if (server_bits < 9 || client_bits < 8) return false;

    out->enabled = true;
    out->server_no_context_takeover = true;
    out->client_no_context_takeover = true;
    out->server_window_bits = server_bits;
    out->client_window_bits = client_bits;

    int n = snprintf(out->response, sizeof(out->response),
                     "permessage-deflate; server_no_context_takeover; "
                     "client_no_context_takeover");
    if (n < 0) return false;
    if (have_server_bits) {
        int m = snprintf(out->response + n, sizeof(out->response) - (size_t)n,
                         "; server_max_window_bits=%d", server_bits);
        if (m < 0) return false;
        n += m;
    }
    if (have_client_bits) {
        int m = snprintf(out->response + n, sizeof(out->response) - (size_t)n,
                         "; client_max_window_bits=%d", client_bits);
        if (m < 0) return false;
        n += m;
    }
    if ((size_t)n >= sizeof(out->response)) return false;
    return true;
}

void ws_deflate_negotiate_request(const cwist_http_request *req, ws_deflate_negotiation *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!req || !ws_deflate_globally_enabled()) return;

    /* req->headers is prepended on parse, so walk matching headers in original
     * wire order to preserve the client's extension preference (RFC 6455
     * section 9.1). */
    size_t n_ext = 0;
    for (const cwist_http_header_node *h = req->headers; h; h = h->next) {
        if (!h->key || !h->key->data || !h->value || !h->value->data) continue;
        if (strcasecmp(h->key->data, "Sec-WebSocket-Extensions") == 0) n_ext++;
    }
    if (n_ext == 0) return;

    const cwist_http_header_node *stack_hdrs[16] = {0};
    const cwist_http_header_node **hdrs = stack_hdrs;
    if (n_ext > 16) {
        hdrs = (const cwist_http_header_node **)cwist_alloc_array(n_ext, sizeof(*hdrs));
        if (!hdrs) return;
    }
    size_t idx = n_ext;
    for (const cwist_http_header_node *h = req->headers; h && idx > 0; h = h->next) {
        if (!h->key || !h->key->data || !h->value || !h->value->data) continue;
        if (strcasecmp(h->key->data, "Sec-WebSocket-Extensions") == 0) hdrs[--idx] = h;
    }

    for (size_t i = 0; i < n_ext; i++) {
        if (!hdrs[i]) continue;
        const char *v = hdrs[i]->value->data;
        size_t vlen = strlen(v);
        const char *p = v;
        const char *end = v + vlen;
        while (p < end) {
            const char *comma = ws_find_unquoted(p, end, ',');
            const char *oe = comma ? comma : end;
            const char *o = p;
            size_t olen = (size_t)(oe - p);
            ws_trim(&o, &olen);
            if (olen > 0 && ws_deflate_try_offer(o, olen, out)) {
                if (hdrs != stack_hdrs) cwist_free(hdrs);
                return;
            }
            p = comma ? comma + 1 : end;
        }
    }
    if (hdrs != stack_hdrs) cwist_free(hdrs);
}

/* ------------------------------------------------------------------ */
/* Pending decision registry (keyed by fd)                            */
/* ------------------------------------------------------------------ */

/* cwist_websocket_upgrade_response() is public and returns before the
 * connection object exists: the reactor attach and graphql-ws paths only
 * get the fd later. The decision is handed over in this table. Paths that
 * hold the request when they build the connection (cwist_websocket_upgrade*
 * and the wss upgrade) carry it directly instead and never use the table.
 *
 * #1507: one entry per fd (a store overwrites the fd's existing entry
 * wherever it sits), a failed store is reported so the caller does not
 * advertise the extension, and entries older than WS_DEFLATE_PENDING_TTL_SEC
 * (the handshake-to-attach gap is microseconds) are reclaimed when the table
 * is full, so leaked entries cannot block new handshakes for good. */
#define WS_DEFLATE_PENDING_SLOTS 1024
#define WS_DEFLATE_PENDING_TTL_SEC 30
typedef struct {
    int fd; /* -1 when free */
    time_t stamp;
    ws_deflate_negotiation neg;
} ws_deflate_pending_entry;

static ws_deflate_pending_entry g_pending[WS_DEFLATE_PENDING_SLOTS];
static pthread_mutex_t g_pending_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool g_pending_init;

static void ws_pending_init_locked(void) {
    if (atomic_load(&g_pending_init)) return;
    for (size_t i = 0; i < WS_DEFLATE_PENDING_SLOTS; i++) g_pending[i].fd = -1;
    atomic_store(&g_pending_init, true);
}

static time_t ws_pending_now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return ts.tv_sec;
}

bool ws_deflate_pending_set(int fd, const ws_deflate_negotiation *neg) {
    if (fd < 0 || !neg) return false;
    time_t now = ws_pending_now();
    pthread_mutex_lock(&g_pending_lock);
    ws_pending_init_locked();
    size_t start = (size_t)((unsigned)fd % WS_DEFLATE_PENDING_SLOTS);
    size_t slot = WS_DEFLATE_PENDING_SLOTS, free_slot = WS_DEFLATE_PENDING_SLOTS;
    size_t stale = WS_DEFLATE_PENDING_SLOTS;
    for (size_t i = 0; i < WS_DEFLATE_PENDING_SLOTS; i++) {
        size_t idx = (start + i) % WS_DEFLATE_PENDING_SLOTS;
        if (g_pending[idx].fd == fd) {
            slot = idx; /* the fd's own entry, wherever it is */
            break;
        }
        if (g_pending[idx].fd == -1) {
            if (free_slot == WS_DEFLATE_PENDING_SLOTS) free_slot = idx;
        } else if (stale == WS_DEFLATE_PENDING_SLOTS &&
                   now - g_pending[idx].stamp > WS_DEFLATE_PENDING_TTL_SEC) {
            stale = idx;
        }
    }
    if (slot == WS_DEFLATE_PENDING_SLOTS) slot = free_slot;
    if (slot == WS_DEFLATE_PENDING_SLOTS) slot = stale;
    bool stored = slot < WS_DEFLATE_PENDING_SLOTS;
    if (stored) {
        g_pending[slot].fd = fd;
        g_pending[slot].stamp = now;
        g_pending[slot].neg = *neg;
    }
    pthread_mutex_unlock(&g_pending_lock);
    return stored;
}

bool ws_deflate_pending_take(int fd, ws_deflate_negotiation *out) {
    if (fd < 0) return false;
    bool found = false;
    pthread_mutex_lock(&g_pending_lock);
    if (atomic_load(&g_pending_init)) {
        size_t start = (size_t)((unsigned)fd % WS_DEFLATE_PENDING_SLOTS);
        for (size_t i = 0; i < WS_DEFLATE_PENDING_SLOTS; i++) {
            size_t idx = (start + i) % WS_DEFLATE_PENDING_SLOTS;
            if (g_pending[idx].fd == fd) {
                if (out) *out = g_pending[idx].neg;
                g_pending[idx].fd = -1;
                found = true;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_pending_lock);
    return found;
}

void ws_deflate_pending_clear(int fd) {
    ws_deflate_pending_take(fd, NULL);
}

size_t ws_deflate_pending_count(void) {
    size_t n = 0;
    pthread_mutex_lock(&g_pending_lock);
    if (atomic_load(&g_pending_init)) {
        for (size_t i = 0; i < WS_DEFLATE_PENDING_SLOTS; i++)
            if (g_pending[i].fd != -1) n++;
    }
    pthread_mutex_unlock(&g_pending_lock);
    return n;
}

/* ------------------------------------------------------------------ */
/* Per-connection codec                                               */
/* ------------------------------------------------------------------ */

ws_deflate *ws_deflate_create(const ws_deflate_negotiation *neg) {
    if (!neg || !neg->enabled) return NULL;
    if (neg->server_window_bits < 9 || neg->server_window_bits > 15 ||
        neg->client_window_bits < 8 || neg->client_window_bits > 15)
        return NULL;
    ws_deflate *d = (ws_deflate *)cwist_alloc(sizeof(*d));
    if (!d) return NULL;
    memset(d, 0, sizeof(*d));
    d->server_window_bits = neg->server_window_bits;
    d->client_window_bits = neg->client_window_bits;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(d);
    return d;
}

void ws_deflate_destroy(ws_deflate *d) {
    if (!d) return;
    cwist_free(d);
}

/* -- shared zlib stream pool ------------------------------------------- */

/* Idle streams kept per kind and window size; more than this are freed on
 * release. In-use streams are bounded by the threads compressing at once. */
#define WS_ZPOOL_IDLE_MAX 16

typedef struct ws_zpool_node {
    z_stream z;
    struct ws_zpool_node *next;
} ws_zpool_node;

typedef struct {
    ws_zpool_node *head;
    unsigned count;
} ws_zpool_list;

static ws_zpool_list g_zpool_deflate[16]; /* indexed by window bits */
static ws_zpool_list g_zpool_inflate[16];
static pthread_mutex_t g_zpool_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_size_t g_zpool_live;

static ws_zpool_node *ws_zpool_pop(ws_zpool_list *l) {
    pthread_mutex_lock(&g_zpool_lock);
    ws_zpool_node *n = l->head;
    if (n) {
        l->head = n->next;
        l->count--;
    }
    pthread_mutex_unlock(&g_zpool_lock);
    return n;
}

/* Return @p n to @p l; false when the list is full (caller frees it). */
static bool ws_zpool_push(ws_zpool_list *l, ws_zpool_node *n) {
    bool kept = false;
    pthread_mutex_lock(&g_zpool_lock);
    if (l->count < WS_ZPOOL_IDLE_MAX) {
        n->next = l->head;
        l->head = n;
        l->count++;
        kept = true;
    }
    pthread_mutex_unlock(&g_zpool_lock);
    return kept;
}

static ws_zpool_node *ws_zpool_get_deflate(int bits) {
    ws_zpool_node *n = ws_zpool_pop(&g_zpool_deflate[bits]);
    if (n) {
        if (deflateReset(&n->z) == Z_OK) return n;
        deflateEnd(&n->z);
        cwist_free(n);
        atomic_fetch_sub(&g_zpool_live, 1);
    }
    n = (ws_zpool_node *)cwist_alloc(sizeof(*n));
    if (!n) return NULL;
    memset(n, 0, sizeof(*n));
    if (deflateInit2(&n->z, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -bits, 8, Z_DEFAULT_STRATEGY) !=
        Z_OK) {
        cwist_free(n);
        return NULL;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(n);
    atomic_fetch_add(&g_zpool_live, 1);
    return n;
}

static void ws_zpool_put_deflate(int bits, ws_zpool_node *n) {
    if (!n) return;
    if (ws_zpool_push(&g_zpool_deflate[bits], n)) return;
    deflateEnd(&n->z);
    cwist_free(n);
    atomic_fetch_sub(&g_zpool_live, 1);
}

static ws_zpool_node *ws_zpool_get_inflate(int bits) {
    /* zlib raw deflate silently upgrades windowBits -8 to -9, so inflate with
     * at least a 9-bit window (512 bytes) to remain interoperable when
     * client_max_window_bits=8 is negotiated (RFC 7692 section 7.1.2.2). */
    if (bits < 9) bits = 9;
    ws_zpool_node *n = ws_zpool_pop(&g_zpool_inflate[bits]);
    if (n) {
        if (inflateReset(&n->z) == Z_OK) return n;
        inflateEnd(&n->z);
        cwist_free(n);
        atomic_fetch_sub(&g_zpool_live, 1);
    }
    n = (ws_zpool_node *)cwist_alloc(sizeof(*n));
    if (!n) return NULL;
    memset(n, 0, sizeof(*n));
    if (inflateInit2(&n->z, -bits) != Z_OK) {
        cwist_free(n);
        return NULL;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(n);
    atomic_fetch_add(&g_zpool_live, 1);
    return n;
}

static void ws_zpool_put_inflate(int bits, ws_zpool_node *n) {
    if (!n) return;
    if (bits < 9) bits = 9;
    if (ws_zpool_push(&g_zpool_inflate[bits], n)) return;
    inflateEnd(&n->z);
    cwist_free(n);
    atomic_fetch_sub(&g_zpool_live, 1);
}

size_t ws_deflate_pool_streams(void) {
    return atomic_load(&g_zpool_live);
}

/* -- blocking binding table (cwist_websocket* -> ws_deflate*) ---------- */

#define WS_DEFLATE_BUCKETS 256u
typedef struct ws_deflate_binding {
    const cwist_websocket *ws;
    ws_deflate *codec;
    struct ws_deflate_binding *next;
} ws_deflate_binding;

static ws_deflate_binding *g_deflate_table[WS_DEFLATE_BUCKETS];
static pthread_mutex_t g_deflate_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint g_deflate_count;

static unsigned ws_deflate_bucket(const cwist_websocket *ws) {
    uintptr_t p = (uintptr_t)ws;
    return (unsigned)((p >> 4) ^ (p >> 12)) % WS_DEFLATE_BUCKETS;
}

bool ws_deflate_bind(const cwist_websocket *ws, ws_deflate *d) {
    if (!ws || !d) return false;
    ws_deflate_binding *b = (ws_deflate_binding *)cwist_alloc(sizeof(*b));
    if (!b) return false;
    b->ws = ws;
    b->codec = d;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(b);
    unsigned i = ws_deflate_bucket(ws);
    pthread_mutex_lock(&g_deflate_lock);
    b->next = g_deflate_table[i];
    g_deflate_table[i] = b;
    atomic_fetch_add(&g_deflate_count, 1);
    pthread_mutex_unlock(&g_deflate_lock);
    return true;
}

ws_deflate *ws_deflate_get(const cwist_websocket *ws) {
    if (!ws || atomic_load(&g_deflate_count) == 0) return NULL;
    unsigned i = ws_deflate_bucket(ws);
    ws_deflate *d = NULL;
    pthread_mutex_lock(&g_deflate_lock);
    for (ws_deflate_binding *b = g_deflate_table[i]; b; b = b->next) {
        if (b->ws == ws) {
            d = b->codec;
            break;
        }
    }
    pthread_mutex_unlock(&g_deflate_lock);
    return d;
}

void ws_deflate_unbind(const cwist_websocket *ws) {
    if (!ws || atomic_load(&g_deflate_count) == 0) return;
    unsigned i = ws_deflate_bucket(ws);
    ws_deflate_binding *found = NULL;
    pthread_mutex_lock(&g_deflate_lock);
    for (ws_deflate_binding **pp = &g_deflate_table[i]; *pp; pp = &(*pp)->next) {
        if ((*pp)->ws == ws) {
            found = *pp;
            *pp = found->next;
            atomic_fetch_sub(&g_deflate_count, 1);
            break;
        }
    }
    pthread_mutex_unlock(&g_deflate_lock);
    if (found) {
        ws_deflate_destroy(found->codec);
        cwist_free(found);
    }
}

bool ws_deflate_frag_compressed(const ws_deflate *d) { return d && d->frag_compressed; }
void ws_deflate_set_frag_compressed(ws_deflate *d, bool v) {
    if (d) d->frag_compressed = v;
}

/* ------------------------------------------------------------------ */
/* Codec                                                              */
/* ------------------------------------------------------------------ */

int ws_deflate_compress_message(ws_deflate *d, const uint8_t *data, size_t len, uint8_t **out_buf,
                                size_t *out_len) {
    if (!d || !out_buf || !out_len || (len > 0 && !data)) return -1;
    *out_buf = NULL;
    *out_len = 0;
    /* RFC 7692 section 6: a message may be sent uncompressed (RSV1 clear).
     * Short messages are, since DEFLATE overhead usually grows them. */
    if (len < ws_deflate_min_bytes()) return 0;
    if (len > (size_t)UINT_MAX) return 0;

    ws_zpool_node *n = ws_zpool_get_deflate(d->server_window_bits);
    if (!n) return -1;
    z_stream *z = &n->z;

    uLong bound = deflateBound(z, (uLong)len);
    int rc = 0;
    uint8_t *out = NULL;
    if (bound <= SIZE_MAX - 17 && (size_t)bound + 16 <= (size_t)UINT_MAX) {
        rc = -1;
        size_t cap = (size_t)bound + 16;
        out = (uint8_t *)cwist_alloc(cap + 1); /* +1 keeps a NUL terminator */
        if (out) {
            z->next_in = (Bytef *)data;
            z->avail_in = (uInt)len;
            z->next_out = out;
            z->avail_out = (uInt)cap;
            if (deflate(z, Z_SYNC_FLUSH) == Z_OK) {
                size_t produced = cap - z->avail_out;
                if (produced >= 4 && out[produced - 4] == 0x00 && out[produced - 3] == 0x00 &&
                    out[produced - 2] == 0xff && out[produced - 1] == 0xff) {
                    produced -= 4;
                    if (produced >= len) {
                        rc = 0; /* no gain: send it as it is */
                    } else {
                        out[produced] = 0x00;
                        *out_buf = out;
                        *out_len = produced;
                        out = NULL;
                        rc = 1;
                    }
                }
            }
        }
    }
    cwist_free(out);
    ws_zpool_put_deflate(d->server_window_bits, n);
    return rc;
}

/* Default cap on one inflated message (#1506). The uncompressed-message caps
 * (64 MiB) are sized for bytes the peer actually sends; with deflate a 64 KiB
 * frame can inflate to 64 MiB, so inflated output gets its own, much smaller
 * default. CWIST_WS_MAX_INFLATED_BYTES raises or lowers it. */
#define WS_DEFLATE_MAX_INFLATED_DEFAULT ((size_t)4u * 1024u * 1024u)

size_t ws_deflate_max_inflated_bytes(void) {
    static _Atomic long long cached = -1;
    long long v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        v = (long long)WS_DEFLATE_MAX_INFLATED_DEFAULT;
        const char *env = getenv("CWIST_WS_MAX_INFLATED_BYTES");
        if (env && *env) {
            char *end = NULL;
            long long parsed = strtoll(env, &end, 10);
            if (end != env && *end == '\0' && parsed > 0) v = parsed;
        }
        /* Keep cap + 2 representable in size_t on 32-bit and 64-bit targets. */
        if ((unsigned long long)v > (unsigned long long)(SIZE_MAX - 2))
            v = (long long)(SIZE_MAX - 2);
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return (size_t)v;
}

#define WS_DEFLATE_INFLATE_CHUNK_IN 16384u
#define WS_DEFLATE_EMPTY_BLOCK_SLACK 4096u

static size_t ws_deflate_max_input_bytes(size_t max_out) {
    size_t overhead = max_out / 16u + 1024u;
    return max_out > SIZE_MAX - overhead ? SIZE_MAX : max_out + overhead;
}

static uint8_t *ws_deflate_inflate_with(z_stream *zs, const uint8_t *data, size_t len,
                                        size_t max_out, size_t max_in, size_t *out_len,
                                        bool *too_big);

uint8_t *ws_deflate_decompress(ws_deflate *d, const uint8_t *data, size_t len, size_t max_out,
                               size_t *out_len, bool *too_big) {
    if (too_big) *too_big = false;
    if (!d || !out_len || (len > 0 && !data)) return NULL;
    *out_len = 0;
    size_t limit = ws_deflate_max_inflated_bytes();
    if (max_out == 0 || max_out > limit) max_out = limit;
    size_t max_in = ws_deflate_max_input_bytes(max_out);
    if (len > max_in) {
        if (too_big) *too_big = true;
        return NULL;
    }

    ws_zpool_node *zn = ws_zpool_get_inflate(d->client_window_bits);
    if (!zn) return NULL;
    uint8_t *res = ws_deflate_inflate_with(&zn->z, data, len, max_out, max_in, out_len, too_big);
    ws_zpool_put_inflate(d->client_window_bits, zn);
    return res;
}

static uint8_t *ws_deflate_inflate_with(z_stream *zs, const uint8_t *data, size_t len,
                                        size_t max_out, size_t max_in, size_t *out_len,
                                        bool *too_big) {
    /* RFC 7692 section 7.2.2: append 0x00 0x00 0xff 0xff to the payload.
     * The input is fed in place and the tail afterwards, so the compressed
     * message is not copied (#1506). */
    static const uint8_t tail[4] = {0x00, 0x00, 0xff, 0xff};
    const uint8_t *in = data;
    size_t in_left = len;
    bool input_drained = (len == 0);
    bool tail_fed = false;
    size_t used_before_tail = 0;
    size_t total_in = 0;
    size_t iters = 0;
    size_t max_iters = max_in / WS_DEFLATE_INFLATE_CHUNK_IN;
    if (max_iters > SIZE_MAX - 256u)
        max_iters = SIZE_MAX;
    else
        max_iters += 256u;

    size_t cap = len > (SIZE_MAX - 64) / 2 ? max_out : len * 2 + 64;
    if (cap < 256) cap = 256;
    if (cap > max_out) cap = max_out;
    /* Room for cap + 1 inflated bytes (one past the cap tells "exactly at
     * the cap" from "over it") plus the NUL terminator. */
    uint8_t *out = (uint8_t *)cwist_alloc(cap + 2);
    if (!out) return NULL;

    size_t used = 0;
    for (;;) {
        if (++iters > max_iters) {
            cwist_free(out);
            return NULL; /* excessive inflate work */
        }
        if (in_left == 0 && input_drained && !tail_fed) {
            in = tail;
            in_left = sizeof(tail);
            tail_fed = true;
            used_before_tail = used;
        }
        size_t room = cap + 1 - used;
        size_t in_step = in_left > WS_DEFLATE_INFLATE_CHUNK_IN ? WS_DEFLATE_INFLATE_CHUNK_IN : in_left;
        uInt chunk_in = in_step > (size_t)UINT_MAX ? UINT_MAX : (uInt)in_step;
        uInt chunk_out = room > (size_t)UINT_MAX ? UINT_MAX : (uInt)room;
        zs->next_in = (Bytef *)in;
        zs->avail_in = chunk_in;
        zs->next_out = out + used;
        zs->avail_out = chunk_out;
        int rc = inflate(zs, Z_SYNC_FLUSH);
        size_t consumed = chunk_in - zs->avail_in;
        in += consumed;
        in_left -= consumed;
        if (!tail_fed) total_in += consumed;
        used += chunk_out - zs->avail_out;
        if (rc != Z_OK && rc != Z_BUF_ERROR && rc != Z_STREAM_END) {
            cwist_free(out);
            return NULL; /* invalid DEFLATE data */
        }
        if (!tail_fed) {
            size_t max_allowed_in =
                used > (SIZE_MAX - WS_DEFLATE_EMPTY_BLOCK_SLACK) / 2u
                    ? SIZE_MAX
                    : used * 2u + WS_DEFLATE_EMPTY_BLOCK_SLACK;
            if (total_in > max_allowed_in) {
                cwist_free(out);
                return NULL; /* empty-block / excessive-input inflate DoS */
            }
        }
        if (used > cap) {
            if (cap >= max_out) {
                cwist_free(out);
                if (too_big) *too_big = true;
                return NULL; /* zip bomb / over the inflated-message cap */
            }
            size_t ncap = cap > max_out / 2 ? max_out : cap * 2;
            uint8_t *nb = (uint8_t *)cwist_alloc(ncap + 2);
            if (!nb) {
                cwist_free(out);
                return NULL;
            }
            memcpy(nb, out, used);
            cwist_free(out);
            out = nb;
            cap = ncap;
            if (rc != Z_STREAM_END) {
                input_drained = false;
                continue;
            }
        }
        if (rc == Z_STREAM_END) {
            /* Reject trailing payload bytes after a BFINAL=1 block and
             * truncated BFINAL=1 blocks that absorbed the synthetic tail. */
            if (tail_fed || in_left > 0) {
                cwist_free(out);
                return NULL;
            }
            break;
        }
        if (zs->avail_out != 0) {
            /* Stopped for lack of input. */
            if (!tail_fed && in_left == 0) {
                input_drained = true;
                continue;
            }
            if (tail_fed && in_left == 0) {
                /* Verify inflate ended on a DEFLATE block boundary and did not
                 * emit fabricated bytes by absorbing the sync tail into a
                 * truncated block. */
                if ((zs->data_type & 128) == 0 || used != used_before_tail) {
                    cwist_free(out);
                    return NULL;
                }
                break;
            }
            if (rc == Z_BUF_ERROR && in_left != 0) {
                cwist_free(out);
                return NULL;
            }
        }
    }

    out[used] = 0x00;
    *out_len = used;
    return out;
}
