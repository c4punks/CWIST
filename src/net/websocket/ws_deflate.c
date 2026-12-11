#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/**
 * @file ws_deflate.c
 * @brief RFC 7692 permessage-deflate negotiation and zlib codec for CWIST.
 */

#include "ws_deflate.h"

#include <cwist/core/mem/alloc.h>
#include <cwist/net/http/http.h>

#include <ctype.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <zlib.h>

struct ws_deflate {
    z_stream deflate;
    z_stream inflate;
    bool deflate_ready;
    bool inflate_ready;
    bool frag_compressed;
};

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

/* Parse a decimal 8..15 window-bits value from a (possibly quoted) param value. */
static bool ws_parse_bits(const char *v, size_t vlen, int *out) {
    if (vlen >= 2 && v[0] == '"' && v[vlen - 1] == '"') {
        v++;
        vlen -= 2;
    }
    if (vlen == 0 || vlen > 2) return false;
    int n = 0;
    for (size_t i = 0; i < vlen; i++) {
        if (v[i] < '0' || v[i] > '9') return false;
        n = n * 10 + (v[i] - '0');
    }
    if (n < 8 || n > 15) return false;
    *out = n;
    return true;
}

/* Try to accept one permessage-deflate offer (already trimmed). */
static bool ws_deflate_try_offer(const char *offer, size_t olen, ws_deflate_negotiation *out) {
    const char *semi = memchr(offer, ';', olen);
    size_t name_len = semi ? (size_t)(semi - offer) : olen;
    const char *name = offer;
    ws_trim(&name, &name_len);
    if (!ws_ci_eq(name, name_len, "permessage-deflate")) return false;

    bool have_server_bits = false, have_client_bits = false;
    bool have_server_nct = false, have_client_nct = false;
    int server_bits = 15, client_bits = 15;

    const char *p = semi ? semi + 1 : NULL;
    const char *end = offer + olen;
    while (p && p < end) {
        const char *next = memchr(p, ';', (size_t)(end - p));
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
            } else if (ws_ci_eq(pn, pn_len, "server_max_window_bits")) {
                if (have_server_bits) return false;
                have_server_bits = true;
                server_bits = 15;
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
    if (!req) return;

    for (const cwist_http_header_node *h = req->headers; h; h = h->next) {
        if (!h->key || !h->key->data || !h->value || !h->value->data) continue;
        if (strcasecmp(h->key->data, "Sec-WebSocket-Extensions") != 0) continue;
        const char *v = h->value->data;
        size_t vlen = strlen(v);
        const char *p = v;
        const char *end = v + vlen;
        while (p < end) {
            const char *comma = memchr(p, ',', (size_t)(end - p));
            const char *oe = comma ? comma : end;
            const char *o = p;
            size_t olen = (size_t)(oe - p);
            ws_trim(&o, &olen);
            if (olen > 0 && ws_deflate_try_offer(o, olen, out)) return;
            p = comma ? comma + 1 : end;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Pending decision registry (keyed by fd)                            */
/* ------------------------------------------------------------------ */

#define WS_DEFLATE_PENDING_SLOTS 1024
typedef struct {
    int fd; /* -1 when free */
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

void ws_deflate_pending_set(int fd, const ws_deflate_negotiation *neg) {
    if (!neg) return;
    pthread_mutex_lock(&g_pending_lock);
    ws_pending_init_locked();
    size_t start = (size_t)((unsigned)fd % WS_DEFLATE_PENDING_SLOTS);
    size_t slot = start;
    for (size_t i = 0; i < WS_DEFLATE_PENDING_SLOTS; i++) {
        size_t idx = (start + i) % WS_DEFLATE_PENDING_SLOTS;
        if (g_pending[idx].fd == fd || g_pending[idx].fd == -1) {
            slot = idx;
            break;
        }
    }
    g_pending[slot].fd = fd;
    g_pending[slot].neg = *neg;
    pthread_mutex_unlock(&g_pending_lock);
}

bool ws_deflate_pending_take(int fd, ws_deflate_negotiation *out) {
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

/* ------------------------------------------------------------------ */
/* Per-connection codec                                               */
/* ------------------------------------------------------------------ */

ws_deflate *ws_deflate_create(const ws_deflate_negotiation *neg) {
    if (!neg || !neg->enabled) return NULL;
    ws_deflate *d = (ws_deflate *)cwist_alloc(sizeof(*d));
    if (!d) return NULL;
    memset(d, 0, sizeof(*d));

    if (deflateInit2(&d->deflate, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -neg->server_window_bits, 8,
                     Z_DEFAULT_STRATEGY) != Z_OK) {
        cwist_free(d);
        return NULL;
    }
    d->deflate_ready = true;

    if (inflateInit2(&d->inflate, -neg->client_window_bits) != Z_OK) {
        deflateEnd(&d->deflate);
        cwist_free(d);
        return NULL;
    }
    d->inflate_ready = true;
    return d;
}

void ws_deflate_destroy(ws_deflate *d) {
    if (!d) return;
    if (d->deflate_ready) deflateEnd(&d->deflate);
    if (d->inflate_ready) inflateEnd(&d->inflate);
    cwist_free(d);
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

uint8_t *ws_deflate_compress(ws_deflate *d, const uint8_t *data, size_t len, size_t *out_len) {
    if (!d || !d->deflate_ready || !out_len) return NULL;
    *out_len = 0;
    if (deflateReset(&d->deflate) != Z_OK) return NULL;

    uLong bound = deflateBound(&d->deflate, (uLong)len);
    if (bound > SIZE_MAX - 16) return NULL;
    size_t cap = (size_t)bound + 16;
    uint8_t *out = (uint8_t *)cwist_alloc(cap + 1); /* +1 keeps a NUL terminator */
    if (!out) return NULL;

    d->deflate.next_in = (Bytef *)data;
    d->deflate.avail_in = (uInt)len;
    d->deflate.next_out = out;
    d->deflate.avail_out = (uInt)cap;

    int rc = deflate(&d->deflate, Z_SYNC_FLUSH);
    if (rc != Z_OK) {
        cwist_free(out);
        return NULL;
    }
    size_t produced = cap - d->deflate.avail_out;
    if (produced < 4 || out[produced - 4] != 0x00 || out[produced - 3] != 0x00 ||
        out[produced - 2] != 0xff || out[produced - 1] != 0xff) {
        cwist_free(out);
        return NULL;
    }
    produced -= 4;
    out[produced] = 0x00;
    *out_len = produced;
    return out;
}

uint8_t *ws_deflate_decompress(ws_deflate *d, const uint8_t *data, size_t len, size_t max_out,
                               size_t *out_len) {
    if (!d || !d->inflate_ready || !out_len || (len > 0 && !data)) return NULL;
    *out_len = 0;
    if (len > SIZE_MAX - 4) return NULL;
    size_t in_len = len + 4;
    uint8_t *inbuf = (uint8_t *)cwist_alloc(in_len);
    if (!inbuf) return NULL;
    if (len) memcpy(inbuf, data, len);
    inbuf[len] = 0x00;
    inbuf[len + 1] = 0x00;
    inbuf[len + 2] = 0xff;
    inbuf[len + 3] = 0xff;

    if (inflateReset(&d->inflate) != Z_OK) {
        cwist_free(inbuf);
        return NULL;
    }

    size_t cap = len * 2 + 64;
    if (cap < 256) cap = 256;
    if (cap > max_out) cap = max_out ? max_out : 1;
    uint8_t *out = (uint8_t *)cwist_alloc(cap + 1); /* +1 keeps a NUL terminator */
    if (!out) {
        cwist_free(inbuf);
        return NULL;
    }

    d->inflate.next_in = inbuf;
    d->inflate.avail_in = (uInt)in_len;
    size_t used = 0;
    int rc = Z_OK;
    for (;;) {
        if (used == cap) {
            if (d->inflate.avail_in == 0) break; /* complete, exactly at the cap */
            if (cap >= max_out) {
                cwist_free(out);
                cwist_free(inbuf);
                return NULL; /* zip-bomb / over the message cap */
            }
            size_t ncap = cap * 2;
            if (ncap > max_out) ncap = max_out;
            uint8_t *nb = (uint8_t *)cwist_alloc(ncap + 1);
            if (!nb) {
                cwist_free(out);
                cwist_free(inbuf);
                return NULL;
            }
            memcpy(nb, out, used);
            cwist_free(out);
            out = nb;
            cap = ncap;
        }
        d->inflate.next_out = out + used;
        d->inflate.avail_out = (uInt)(cap - used);
        rc = inflate(&d->inflate, Z_SYNC_FLUSH);
        used = cap - d->inflate.avail_out;
        if (rc == Z_OK) {
            if (d->inflate.avail_in == 0 && d->inflate.avail_out != 0) break;
            continue;
        }
        if (rc == Z_BUF_ERROR) {
            if (d->inflate.avail_in == 0) break;
            cwist_free(out);
            cwist_free(inbuf);
            return NULL;
        }
        if (rc == Z_STREAM_END) break;
        cwist_free(out);
        cwist_free(inbuf);
        return NULL;
    }

    cwist_free(inbuf);
    out[used] = 0x00;
    *out_len = used;
    return out;
}
