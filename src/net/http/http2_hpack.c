/**
 * @file http2_hpack.c
 * @brief HPACK static/dynamic tables, Huffman/integer/string codecs, and header encoding/decoding.
 * @author Lee Yunjin
 * @date 2026-04-27
 */

#include "http2_internal.h"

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
int cwist_h2_priv_decode_header_block(h2_conn *hc, h2_stream *s, const unsigned char *payload,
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
size_t cwist_h2_priv_encode_literal_header(unsigned char *dst, size_t dst_cap, const char *name,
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
bool cwist_h2_priv_status_forbids_body(int status_code) {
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
bool cwist_h2_priv_materialize_stream_body(cwist_http_response *res) {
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

uint64_t cwist_h2_priv_header_pairs_list_size(const cwist_http2_header *pairs, size_t count) {
    uint64_t total = 0;
    for (size_t i = 0; i < count; i++) {
        if (!pairs[i].name || !pairs[i].value) continue;
        total = h2_header_list_add(total, strlen(pairs[i].name), strlen(pairs[i].value));
    }
    return total;
}

/* Header list size of a response header section: :status plus @p headers. */
uint64_t cwist_h2_priv_status_headers_list_size(int status, const cwist_http2_header *headers,
                                            size_t count) {
    char status_str[16];
    snprintf(status_str, sizeof(status_str), "%d", status);
    uint64_t list_size = h2_header_list_add(0, 7, strlen(status_str));
    uint64_t pairs_size = cwist_h2_priv_header_pairs_list_size(headers, count);
    return (pairs_size > UINT64_MAX - list_size) ? UINT64_MAX : list_size + pairs_size;
}

bool cwist_h2_priv_exceeds_peer_header_list_size(const h2_conn *hc, uint64_t list_size) {
    if (!hc) return false;
    uint64_t limit = atomic_load_explicit(&hc->peer_max_header_list_size, memory_order_acquire);
    return list_size > limit;
}

size_t cwist_h2_priv_encode_response_headers(cwist_http_response *res, unsigned char *dst,
                                         size_t dst_cap, bool grpc_mode, bool head,
                                         uint64_t *out_list_size) {
    if (!cwist_h2_priv_materialize_stream_body(res)) return 0;
    size_t pos = 0;
    uint64_t list_size = 0;
    const bool bodyless = cwist_h2_priv_status_forbids_body(res->status_code);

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
            cwist_h2_priv_encode_literal_header(dst + pos, dst_cap - pos, curr->key->data, curr->value->data);
        if (n == 0) return 0;
        pos += n;
        list_size = h2_header_list_add(list_size, curr->key->size, curr->value->size);

        curr = curr->next;
    }

    if (out_list_size) *out_list_size = list_size;
    return pos;
}
