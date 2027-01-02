#ifndef CWIST_WS_FRAME_VALIDATION_H
#define CWIST_WS_FRAME_VALIDATION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Unmask len bytes from src into dst using the 4-byte WebSocket mask starting
 * at stream byte index offset (dst[k] = src[k] ^ mask[(offset + k) & 3]).
 * Safe for unaligned buffers, strict aliasing, and in-place (dst == src). */
static inline void cwist_ws_unmask_copy(uint8_t *dst, const uint8_t *src, size_t len,
                                        const uint8_t mask[4], size_t offset) {
    size_t i = 0;
    size_t m = offset & 3u;
    if (len >= 8) {
        uint8_t m8[8];
        for (size_t k = 0; k < 8; k++) m8[k] = mask[(m + k) & 3u];
        uint64_t mask64;
        memcpy(&mask64, m8, sizeof(mask64));
        for (; i + 8 <= len; i += 8) {
            uint64_t w;
            memcpy(&w, src + i, sizeof(w));
            w ^= mask64;
            memcpy(dst + i, &w, sizeof(w));
        }
    }
    for (; i < len; i++) {
        dst[i] = (uint8_t)(src[i] ^ mask[(m + i) & 3u]);
    }
}

static inline bool cwist_ws_internal_send_args_valid(uint8_t opcode, size_t len) {
    if (opcode != 0x0 && opcode != 0x1 && opcode != 0x2 && opcode != 0x8 && opcode != 0x9 &&
        opcode != 0xA)
        return false;
    return opcode < 0x8 || len <= 125;
}

static inline bool cwist_ws_internal_close_code_valid(uint16_t code) {
    if (code < 1000 || code >= 5000 || code == 1004 || code == 1005 || code == 1006 ||
        code == 1015)
        return false;
    return code <= 1014 || code >= 3000;
}

static inline bool cwist_ws_internal_utf8_valid(const uint8_t *data, size_t len) {
    size_t i = 0;
    while (i < len) {
        while (i + 8 <= len) {
            uint64_t w;
            memcpy(&w, data + i, sizeof(w));
            if (w & 0x8080808080808080ULL) break;
            i += 8;
        }
        if (i >= len) break;
        uint8_t c = data[i++];
        if (c < 0x80) continue;
        if (c >= 0xC2 && c <= 0xDF) {
            if (i >= len || (data[i] & 0xC0) != 0x80) return false;
            i++;
            continue;
        }
        if (c >= 0xE0 && c <= 0xEF) {
            if (i + 1 >= len || (data[i + 1] & 0xC0) != 0x80) return false;
            if (c == 0xE0) {
                if (data[i] < 0xA0 || data[i] > 0xBF) return false;
            } else if (c == 0xED) {
                if (data[i] < 0x80 || data[i] > 0x9F) return false;
            } else if ((data[i] & 0xC0) != 0x80) {
                return false;
            }
            i += 2;
            continue;
        }
        if (c >= 0xF0 && c <= 0xF4) {
            if (i + 2 >= len || (data[i + 1] & 0xC0) != 0x80 ||
                (data[i + 2] & 0xC0) != 0x80)
                return false;
            if (c == 0xF0) {
                if (data[i] < 0x90 || data[i] > 0xBF) return false;
            } else if (c == 0xF4) {
                if (data[i] < 0x80 || data[i] > 0x8F) return false;
            } else if ((data[i] & 0xC0) != 0x80) {
                return false;
            }
            i += 3;
            continue;
        }
        return false;
    }
    return true;
}

/* Length of the UTF-8 sequence that starts with lead byte c and the valid
 * range of its second byte (RFC 3629 section 4), or 0 for a byte that cannot
 * start a sequence. */
static inline size_t cwist_ws_internal_utf8_seq(uint8_t c, uint8_t *lo, uint8_t *hi) {
    *lo = 0x80;
    *hi = 0xBF;
    if (c < 0x80) return 1;
    if (c >= 0xC2 && c <= 0xDF) return 2;
    if (c >= 0xE0 && c <= 0xEF) {
        if (c == 0xE0) *lo = 0xA0;
        if (c == 0xED) *hi = 0x9F;
        return 3;
    }
    if (c >= 0xF0 && c <= 0xF4) {
        if (c == 0xF0) *lo = 0x90;
        if (c == 0xF4) *hi = 0x8F;
        return 4;
    }
    return 0;
}

/* True when data is valid UTF-8 except that it may end inside a sequence
 * whose bytes so far are valid: a message fragment that a later fragment
 * can still complete. */
static inline bool cwist_ws_internal_utf8_prefix_valid(const uint8_t *data, size_t len) {
    size_t i = 0;
    while (i < len) {
        uint8_t lo, hi;
        size_t n = cwist_ws_internal_utf8_seq(data[i], &lo, &hi);
        if (n == 0) return false;
        for (size_t k = 1; k < n; k++) {
            if (i + k >= len) return true; /* truncated, valid so far */
            uint8_t b = data[i + k];
            if (k == 1 ? (b < lo || b > hi) : (b & 0xC0) != 0x80) return false;
        }
        i += n;
    }
    return true;
}

/* Fail-fast check for a fragmented text message (RFC 6455 section 8.1):
 * buf[0..old_len) already passed this check and new bytes were appended up
 * to new_len. Re-checks only from the last sequence start before old_len, so
 * the cost is proportional to the new fragment. */
static inline bool cwist_ws_internal_utf8_append_valid(const uint8_t *buf, size_t old_len,
                                                       size_t new_len) {
    if (new_len == old_len) return true;
    size_t start = old_len >= 3 ? old_len - 3 : 0;
    while (start < old_len && (buf[start] & 0xC0) == 0x80) start++;
    return cwist_ws_internal_utf8_prefix_valid(buf + start, new_len - start);
}

/* Streaming UTF-8 check. The state holds the bytes of a sequence that the
 * input so far ends inside (at most 3), so a message can be checked as its
 * bytes arrive, across frame and read boundaries. Returns false as soon as
 * the bytes cannot be valid UTF-8 (RFC 6455 section 8.1 fail-fast). */
typedef struct {
    uint8_t pend[4];
    uint8_t pend_len;
} cwist_ws_utf8_stream;

static inline bool cwist_ws_internal_utf8_stream_feed(cwist_ws_utf8_stream *st,
                                                      const uint8_t *data, size_t len) {
    size_t i = 0;
    while (i < len) {
        if (st->pend_len == 0) {
            /* Fast path for ASCII runs. */
            while (i + 8 <= len) {
                uint64_t w;
                memcpy(&w, data + i, sizeof(w));
                if (w & 0x8080808080808080ULL) break;
                i += 8;
            }
            if (i >= len) break;
            if (data[i] < 0x80) {
                i++;
                continue;
            }
            st->pend[0] = data[i++];
            st->pend_len = 1;
        } else {
            st->pend[st->pend_len++] = data[i++];
        }
        uint8_t lo, hi;
        size_t n = cwist_ws_internal_utf8_seq(st->pend[0], &lo, &hi);
        if (n == 0) return false;
        size_t k = (size_t)st->pend_len - 1;
        if (k >= 1) {
            uint8_t b = st->pend[k];
            if (k == 1 ? (b < lo || b > hi) : (b & 0xC0) != 0x80) return false;
        }
        if (st->pend_len == n) st->pend_len = 0;
    }
    return true;
}

/* Seed a stream with the incomplete trailing sequence of an already-checked
 * prefix buf[0..len), e.g. the reassembled fragments of a text message. */
static inline void cwist_ws_internal_utf8_stream_seed(cwist_ws_utf8_stream *st,
                                                      const uint8_t *buf, size_t len) {
    st->pend_len = 0;
    size_t start = len >= 3 ? len - 3 : 0;
    while (start < len && (buf[start] & 0xC0) == 0x80) start++;
    if (start < len) (void)cwist_ws_internal_utf8_stream_feed(st, buf + start, len - start);
}

static inline int cwist_ws_internal_close_error(const uint8_t *payload, size_t len) {
    if (len == 0) return 0;
    if (len == 1) return 1002;
    uint16_t code = (uint16_t)((uint16_t)payload[0] << 8 | payload[1]);
    if (!cwist_ws_internal_close_code_valid(code)) return 1002;
    return cwist_ws_internal_utf8_valid(payload + 2, len - 2) ? 0 : 1007;
}

#endif
