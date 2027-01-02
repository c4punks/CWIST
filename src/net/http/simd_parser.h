#ifndef __CWIST_SIMD_PARSER_H__
#define __CWIST_SIMD_PARSER_H__

#include "../../core/utils/simd_dispatch.h"

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

/**
 * @brief Search for a character in a buffer using runtime-dispatched SIMD.
 *
 * Short inputs (< 16 bytes) take an inline memchr fast path to avoid indirect
 * dispatch overhead; longer inputs route through cwist_simd_get_ops().
 */
static inline const char *cwist_simd_find_char(const char *buf, size_t len, char c) {
    if (!buf || len == 0) return NULL;
    if (len < 16) return (const char *)memchr(buf, (int)(unsigned char)c, len);
    return cwist_simd_get_ops()->find_char(buf, len, c);
}

/**
 * @brief Search for CRLF ("\r\n") in a buffer using runtime-dispatched SIMD.
 * @return Pointer to '\r' in the first "\r\n", or NULL if not found.
 */
static inline const char *cwist_simd_find_crlf(const char *buf, size_t len) {
    if (!buf || len < 2) return NULL;
    const char *curr = buf;
    size_t remaining = len;
    while (remaining >= 2) {
        const char *cr = cwist_simd_find_char(curr, remaining, '\r');
        if (!cr) return NULL;
        if (cr + 1 < buf + len && cr[1] == '\n') return cr;
        size_t consumed = (size_t)(cr + 1 - curr);
        curr += consumed;
        remaining -= consumed;
    }
    return NULL;
}

/**
 * @brief Search for double CRLF ("\r\n\r\n") marking the end of HTTP headers.
 * @return Pointer to the first '\r' of "\r\n\r\n", or NULL if not found.
 */
static inline const char *cwist_simd_find_crlfcrlf(const char *buf, size_t len) {
    if (!buf || len < 4) return NULL;
    if (len < 19) {
        const char *curr = buf;
        size_t remaining = len;
        while (remaining >= 4) {
            const char *cr = (const char *)memchr(curr, '\r', remaining - 3);
            if (!cr) return NULL;
            if (cr[1] == '\n' && cr[2] == '\r' && cr[3] == '\n') return cr;
            size_t step = (size_t)(cr + 1 - curr);
            curr += step;
            remaining -= step;
        }
        return NULL;
    }
    return cwist_simd_get_ops()->find_crlfcrlf(buf, len);
}

#endif /* __CWIST_SIMD_PARSER_H__ */
