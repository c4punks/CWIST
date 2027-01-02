#include "simd_dispatch.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#if defined(__SSE2__) || defined(_M_AMD64) || defined(_M_X64)
#include <emmintrin.h>
#define CWIST_DISPATCH_HAVE_SSE2 1
#endif
#if defined(__AVX2__)
#include <immintrin.h>
#define CWIST_DISPATCH_HAVE_AVX2_BUILTIN 1
#define CWIST_DISPATCH_HAVE_AVX2 1
#elif (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define CWIST_DISPATCH_HAVE_AVX2_TARGET 1
#define CWIST_DISPATCH_HAVE_AVX2 1
#endif
#elif defined(__ARM_NEON) || defined(__ARM_NEON__) || defined(__aarch64__)
#include <arm_neon.h>
#define CWIST_DISPATCH_HAVE_NEON 1
#elif (defined(__riscv) || defined(__riscv__)) && defined(__riscv_vector)
#include <riscv_vector.h>
#define CWIST_DISPATCH_HAVE_RVV 1
#elif (defined(__powerpc__) || defined(__ppc__) || defined(__PPC__) || defined(__PPC64__) || \
       defined(__ppc64le__) || defined(_ARCH_PPC)) &&                                        \
    (defined(__ALTIVEC__) || defined(__VSX__))
#include <altivec.h>
#undef vector
#undef pixel
#undef bool
#define CWIST_DISPATCH_HAVE_ALTIVEC 1
#elif (defined(__mips__) || defined(__mips64) || defined(__mips64__) || defined(__mips_msa)) && \
    defined(__mips_msa)
#include <msa.h>
#define CWIST_DISPATCH_HAVE_MSA 1
#endif

#if defined(__linux__) && defined(__arm__) && !defined(__aarch64__) && \
    defined(CWIST_DISPATCH_HAVE_NEON)
#include <sys/auxv.h>
#endif

static inline bool is_json_escape_byte(unsigned char c) {
    return c < 0x20u || c == '"' || c == '\\';
}

/* --- Pure C scalar reference backend (always compiled) --- */

static const char *scalar_find_char(const char *buf, size_t len, char c) {
    if (!buf || len == 0) return NULL;
    return (const char *)memchr(buf, (int)(unsigned char)c, len);
}

static const char *scalar_find_crlfcrlf(const char *buf, size_t len) {
    if (!buf || len < 4) return NULL;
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

static size_t scalar_find_json_escape(const char *buf, size_t len) {
    if (!buf) return 0;
    for (size_t i = 0; i < len; i++) {
        if (is_json_escape_byte((unsigned char)buf[i])) return i;
    }
    return len;
}

static void scalar_ws_unmask(uint8_t *dst, const uint8_t *src, size_t len, const uint8_t mask[4],
                             size_t offset) {
    size_t m = offset & 3u;
    for (size_t i = 0; i < len; i++) {
        dst[i] = (uint8_t)(src[i] ^ mask[(m + i) & 3u]);
    }
}

const cwist_simd_ops_t cwist_simd_ops_scalar = {
    .name = "scalar",
    .find_char = scalar_find_char,
    .find_crlfcrlf = scalar_find_crlfcrlf,
    .find_json_escape = scalar_find_json_escape,
    .ws_unmask = scalar_ws_unmask,
};

/* --- 64-bit SWAR backend --- */

#if defined(__SIZEOF_POINTER__) && __SIZEOF_POINTER__ == 8

static inline uint64_t swar_has_zero(uint64_t x) {
    return (x - 0x0101010101010101ULL) & ~x & 0x8080808080808080ULL;
}

static inline uint64_t swar_lt_0x20(uint64_t x) {
    uint64_t tmp = ((x & 0x7F7F7F7F7F7F7F7FULL) + 0x6060606060606060ULL) | x;
    return ~tmp & 0x8080808080808080ULL;
}

static const char *swar_find_char(const char *buf, size_t len, char c) {
    if (!buf || len == 0) return NULL;
    size_t i = 0;
    uint64_t target64 = (uint64_t)(uint8_t)c * 0x0101010101010101ULL;
    while (i + 8 <= len) {
        uint64_t chunk64;
        memcpy(&chunk64, buf + i, sizeof(chunk64));
        if (swar_has_zero(chunk64 ^ target64) != 0) {
            for (size_t k = 0; k < 8; k++) {
                if (buf[i + k] == c) return buf + i + k;
            }
        }
        i += 8;
    }
    if (i < len) {
        return (const char *)memchr(buf + i, (int)(unsigned char)c, len - i);
    }
    return NULL;
}

static const char *swar_find_crlfcrlf(const char *buf, size_t len) {
    if (!buf || len < 4) return NULL;
    const char *curr = buf;
    size_t remaining = len;
    while (remaining >= 4) {
        const char *cr = swar_find_char(curr, remaining - 3, '\r');
        if (!cr) return NULL;
        if (cr[1] == '\n' && cr[2] == '\r' && cr[3] == '\n') return cr;
        size_t step = (size_t)(cr + 1 - curr);
        curr += step;
        remaining -= step;
    }
    return NULL;
}

static size_t swar_find_json_escape(const char *buf, size_t len) {
    if (!buf) return 0;
    size_t i = 0;
    const uint64_t quot64 = (uint64_t)'"' * 0x0101010101010101ULL;
    const uint64_t bs64 = (uint64_t)'\\' * 0x0101010101010101ULL;
    while (i + 8 <= len) {
        uint64_t v;
        memcpy(&v, buf + i, sizeof(v));
        uint64_t hit = swar_lt_0x20(v) | swar_has_zero(v ^ quot64) | swar_has_zero(v ^ bs64);
        if (hit != 0) {
            for (size_t k = 0; k < 8; k++) {
                if (is_json_escape_byte((unsigned char)buf[i + k])) return i + k;
            }
        }
        i += 8;
    }
    for (; i < len; i++) {
        if (is_json_escape_byte((unsigned char)buf[i])) return i;
    }
    return len;
}

static void swar_ws_unmask(uint8_t *dst, const uint8_t *src, size_t len, const uint8_t mask[4],
                           size_t offset) {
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

const cwist_simd_ops_t cwist_simd_ops_swar = {
    .name = "swar",
    .find_char = swar_find_char,
    .find_crlfcrlf = swar_find_crlfcrlf,
    .find_json_escape = swar_find_json_escape,
    .ws_unmask = swar_ws_unmask,
};

#endif /* 64-bit */

/* --- x86 SSE2 backend --- */

#if defined(CWIST_DISPATCH_HAVE_SSE2)

static const char *sse2_find_char(const char *buf, size_t len, char c) {
    if (!buf || len == 0) return NULL;
    size_t i = 0;
    __m128i target = _mm_set1_epi8(c);
    while (i + 16 <= len) {
        __m128i chunk = _mm_loadu_si128((const __m128i *)(const void *)(buf + i));
        uint32_t mask = (uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(chunk, target));
        if (mask != 0) return buf + i + (size_t)__builtin_ctz(mask);
        i += 16;
    }
    if (i < len) {
        return (const char *)memchr(buf + i, (int)(unsigned char)c, len - i);
    }
    return NULL;
}

static const char *sse2_find_crlfcrlf(const char *buf, size_t len) {
    if (!buf || len < 4) return NULL;
    size_t i = 0;
    const __m128i cr_v = _mm_set1_epi8('\r');
    const __m128i lf_v = _mm_set1_epi8('\n');
    while (i + 16 + 3 <= len) {
        __m128i v0 = _mm_loadu_si128((const __m128i *)(const void *)(buf + i));
        __m128i v1 = _mm_loadu_si128((const __m128i *)(const void *)(buf + i + 1));
        __m128i v2 = _mm_loadu_si128((const __m128i *)(const void *)(buf + i + 2));
        __m128i v3 = _mm_loadu_si128((const __m128i *)(const void *)(buf + i + 3));
        __m128i m = _mm_and_si128(_mm_and_si128(_mm_cmpeq_epi8(v0, cr_v), _mm_cmpeq_epi8(v1, lf_v)),
                                  _mm_and_si128(_mm_cmpeq_epi8(v2, cr_v), _mm_cmpeq_epi8(v3, lf_v)));
        uint32_t mask = (uint32_t)_mm_movemask_epi8(m);
        if (mask != 0) return buf + i + (size_t)__builtin_ctz(mask);
        i += 16;
    }
    return scalar_find_crlfcrlf(buf + i, len - i);
}

static size_t sse2_find_json_escape(const char *buf, size_t len) {
    if (!buf) return 0;
    size_t i = 0;
    const __m128i zero = _mm_setzero_si128();
    const __m128i mask_e0 = _mm_set1_epi8((char)0xE0);
    const __m128i quot_v = _mm_set1_epi8('"');
    const __m128i bs_v = _mm_set1_epi8('\\');
    while (i + 16 <= len) {
        __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(buf + i));
        __m128i m_ctrl = _mm_cmpeq_epi8(_mm_and_si128(v, mask_e0), zero);
        __m128i m_quot = _mm_cmpeq_epi8(v, quot_v);
        __m128i m_bs = _mm_cmpeq_epi8(v, bs_v);
        __m128i m = _mm_or_si128(m_ctrl, _mm_or_si128(m_quot, m_bs));
        uint32_t mask = (uint32_t)_mm_movemask_epi8(m);
        if (mask != 0) return i + (size_t)__builtin_ctz(mask);
        i += 16;
    }
    for (; i < len; i++) {
        if (is_json_escape_byte((unsigned char)buf[i])) return i;
    }
    return len;
}

static void sse2_ws_unmask(uint8_t *dst, const uint8_t *src, size_t len, const uint8_t mask[4],
                           size_t offset) {
    size_t i = 0;
    size_t m = offset & 3u;
    if (len >= 16) {
        uint8_t m16[16];
        for (size_t k = 0; k < 16; k++) m16[k] = mask[(m + k) & 3u];
        __m128i mv = _mm_loadu_si128((const __m128i *)(const void *)m16);
        for (; i + 16 <= len; i += 16) {
            __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(src + i));
            _mm_storeu_si128((__m128i *)(void *)(dst + i), _mm_xor_si128(v, mv));
        }
    }
    for (; i < len; i++) {
        dst[i] = (uint8_t)(src[i] ^ mask[(m + i) & 3u]);
    }
}

const cwist_simd_ops_t cwist_simd_ops_sse2 = {
    .name = "sse2",
    .find_char = sse2_find_char,
    .find_crlfcrlf = sse2_find_crlfcrlf,
    .find_json_escape = sse2_find_json_escape,
    .ws_unmask = sse2_ws_unmask,
};

#endif /* SSE2 */

/* --- x86_64 AVX2 backend (isolated target attribute for portable binaries) --- */

#if defined(CWIST_DISPATCH_HAVE_AVX2)

#if defined(CWIST_DISPATCH_HAVE_AVX2_TARGET)
#define CWIST_AVX2_ATTR __attribute__((target("avx2")))
#else
#define CWIST_AVX2_ATTR
#endif

CWIST_AVX2_ATTR
static const char *avx2_find_char(const char *buf, size_t len, char c) {
    if (!buf || len == 0) return NULL;
    size_t i = 0;
    __m256i target = _mm256_set1_epi8(c);
    while (i + 32 <= len) {
        __m256i chunk = _mm256_loadu_si256((const __m256i *)(const void *)(buf + i));
        uint32_t mask = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, target));
        if (mask != 0) return buf + i + (size_t)__builtin_ctz(mask);
        i += 32;
    }
    if (i + 16 <= len) {
        __m128i chunk = _mm_loadu_si128((const __m128i *)(const void *)(buf + i));
        __m128i t128 = _mm256_castsi256_si128(target);
        uint32_t mask = (uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(chunk, t128));
        if (mask != 0) return buf + i + (size_t)__builtin_ctz(mask);
        i += 16;
    }
    if (i < len) {
        return (const char *)memchr(buf + i, (int)(unsigned char)c, len - i);
    }
    return NULL;
}

CWIST_AVX2_ATTR
static const char *avx2_find_crlfcrlf(const char *buf, size_t len) {
    if (!buf || len < 4) return NULL;
    size_t i = 0;
    const __m256i cr_v = _mm256_set1_epi8('\r');
    const __m256i lf_v = _mm256_set1_epi8('\n');
    while (i + 32 + 3 <= len) {
        __m256i v0 = _mm256_loadu_si256((const __m256i *)(const void *)(buf + i));
        __m256i v1 = _mm256_loadu_si256((const __m256i *)(const void *)(buf + i + 1));
        __m256i v2 = _mm256_loadu_si256((const __m256i *)(const void *)(buf + i + 2));
        __m256i v3 = _mm256_loadu_si256((const __m256i *)(const void *)(buf + i + 3));
        __m256i m = _mm256_and_si256(_mm256_cmpeq_epi8(v0, cr_v), _mm256_cmpeq_epi8(v1, lf_v));
        m = _mm256_and_si256(m, _mm256_cmpeq_epi8(v2, cr_v));
        m = _mm256_and_si256(m, _mm256_cmpeq_epi8(v3, lf_v));
        uint32_t mask = (uint32_t)_mm256_movemask_epi8(m);
        if (mask != 0) return buf + i + (size_t)__builtin_ctz(mask);
        i += 32;
    }
    return sse2_find_crlfcrlf(buf + i, len - i);
}

CWIST_AVX2_ATTR
static size_t avx2_find_json_escape(const char *buf, size_t len) {
    if (!buf) return 0;
    size_t i = 0;
    const __m256i zero = _mm256_setzero_si256();
    const __m256i mask_e0 = _mm256_set1_epi8((char)0xE0);
    const __m256i quot_v = _mm256_set1_epi8('"');
    const __m256i bs_v = _mm256_set1_epi8('\\');
    while (i + 32 <= len) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(const void *)(buf + i));
        __m256i m_ctrl = _mm256_cmpeq_epi8(_mm256_and_si256(v, mask_e0), zero);
        __m256i m_quot = _mm256_cmpeq_epi8(v, quot_v);
        __m256i m_bs = _mm256_cmpeq_epi8(v, bs_v);
        __m256i m = _mm256_or_si256(m_ctrl, _mm256_or_si256(m_quot, m_bs));
        uint32_t mask = (uint32_t)_mm256_movemask_epi8(m);
        if (mask != 0) return i + (size_t)__builtin_ctz(mask);
        i += 32;
    }
    return i + sse2_find_json_escape(buf + i, len - i);
}

CWIST_AVX2_ATTR
static void avx2_ws_unmask(uint8_t *dst, const uint8_t *src, size_t len, const uint8_t mask[4],
                           size_t offset) {
    size_t i = 0;
    size_t m = offset & 3u;
    if (len >= 32) {
        uint8_t m32[32];
        for (size_t k = 0; k < 32; k++) m32[k] = mask[(m + k) & 3u];
        __m256i mv = _mm256_loadu_si256((const __m256i *)(const void *)m32);
        for (; i + 32 <= len; i += 32) {
            __m256i v = _mm256_loadu_si256((const __m256i *)(const void *)(src + i));
            _mm256_storeu_si256((__m256i *)(void *)(dst + i), _mm256_xor_si256(v, mv));
        }
    }
    sse2_ws_unmask(dst + i, src + i, len - i, mask, offset + i);
}

const cwist_simd_ops_t cwist_simd_ops_avx2 = {
    .name = "avx2",
    .find_char = avx2_find_char,
    .find_crlfcrlf = avx2_find_crlfcrlf,
    .find_json_escape = avx2_find_json_escape,
    .ws_unmask = avx2_ws_unmask,
};

#endif /* AVX2 */

/* --- ARM/AArch64 NEON backend with branchless nibble-mask extraction --- */

#if defined(CWIST_DISPATCH_HAVE_NEON)

static inline uint64_t neon_mask16_bits(uint8x16_t mask) {
    uint8x8_t nibbles = vshrn_n_u16(vreinterpretq_u16_u8(mask), 4);
    return vget_lane_u64(vreinterpret_u64_u8(nibbles), 0);
}

static inline size_t neon_first_match16(uint8x16_t mask) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return (size_t)(__builtin_ctzll(neon_mask16_bits(mask)) >> 2);
#else
    uint8_t lanes[16];
    vst1q_u8(lanes, mask);
    for (size_t k = 0; k < 16; k++) {
        if (lanes[k] != 0) return k;
    }
    return 0;
#endif
}

static const char *neon_find_char(const char *buf, size_t len, char c) {
    if (!buf || len == 0) return NULL;
    size_t i = 0;
    uint8x16_t target = vdupq_n_u8((uint8_t)c);
#if defined(__aarch64__)
    while (i + 64 <= len) {
        uint8x16_t c0 = vceqq_u8(vld1q_u8((const uint8_t *)(buf + i)), target);
        uint8x16_t c1 = vceqq_u8(vld1q_u8((const uint8_t *)(buf + i + 16)), target);
        uint8x16_t c2 = vceqq_u8(vld1q_u8((const uint8_t *)(buf + i + 32)), target);
        uint8x16_t c3 = vceqq_u8(vld1q_u8((const uint8_t *)(buf + i + 48)), target);
        uint8x16_t any = vorrq_u8(vorrq_u8(c0, c1), vorrq_u8(c2, c3));
        if (vmaxvq_u8(any) != 0) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
            uint64_t b0 = neon_mask16_bits(c0);
            if (b0 != 0) return buf + i + (size_t)(__builtin_ctzll(b0) >> 2);
            uint64_t b1 = neon_mask16_bits(c1);
            if (b1 != 0) return buf + i + 16 + (size_t)(__builtin_ctzll(b1) >> 2);
            uint64_t b2 = neon_mask16_bits(c2);
            if (b2 != 0) return buf + i + 32 + (size_t)(__builtin_ctzll(b2) >> 2);
            return buf + i + 48 + (size_t)(__builtin_ctzll(neon_mask16_bits(c3)) >> 2);
#else
            if (vmaxvq_u8(c0) != 0) return buf + i + neon_first_match16(c0);
            if (vmaxvq_u8(c1) != 0) return buf + i + 16 + neon_first_match16(c1);
            if (vmaxvq_u8(c2) != 0) return buf + i + 32 + neon_first_match16(c2);
            return buf + i + 48 + neon_first_match16(c3);
#endif
        }
        i += 64;
    }
    while (i + 32 <= len) {
        uint8x16_t c0 = vceqq_u8(vld1q_u8((const uint8_t *)(buf + i)), target);
        uint8x16_t c1 = vceqq_u8(vld1q_u8((const uint8_t *)(buf + i + 16)), target);
        if (vmaxvq_u8(vorrq_u8(c0, c1)) != 0) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
            uint64_t b0 = neon_mask16_bits(c0);
            if (b0 != 0) return buf + i + (size_t)(__builtin_ctzll(b0) >> 2);
            return buf + i + 16 + (size_t)(__builtin_ctzll(neon_mask16_bits(c1)) >> 2);
#else
            if (vmaxvq_u8(c0) != 0) return buf + i + neon_first_match16(c0);
            return buf + i + 16 + neon_first_match16(c1);
#endif
        }
        i += 32;
    }
#endif
    while (i + 16 <= len) {
        uint8x16_t cmp = vceqq_u8(vld1q_u8((const uint8_t *)(buf + i)), target);
#if defined(__aarch64__)
        if (vmaxvq_u8(cmp) != 0) return buf + i + neon_first_match16(cmp);
#else
        uint64_t bits = neon_mask16_bits(cmp);
        if (bits != 0) return buf + i + (size_t)(__builtin_ctzll(bits) >> 2);
#endif
        i += 16;
    }
    if (i < len) {
        return (const char *)memchr(buf + i, (int)(unsigned char)c, len - i);
    }
    return NULL;
}

static const char *neon_find_crlfcrlf(const char *buf, size_t len) {
    if (!buf || len < 4) return NULL;
    size_t i = 0;
    const uint8x16_t cr_v = vdupq_n_u8((uint8_t)'\r');
    const uint8x16_t lf_v = vdupq_n_u8((uint8_t)'\n');
    /* Use vextq_u8 sliding window so each 16-byte chunk is loaded only once
     * (1 load per 16 bytes instead of 4 overlapping unaligned loads). */
    if (len >= 32) {
        uint8x16_t cur = vld1q_u8((const uint8_t *)buf);
        uint8x16_t cur_cr = vceqq_u8(cur, cr_v);
        uint8x16_t cur_lf = vceqq_u8(cur, lf_v);
        while (i + 32 <= len) {
            uint8x16_t nxt = vld1q_u8((const uint8_t *)(buf + i + 16));
            uint8x16_t nxt_cr = vceqq_u8(nxt, cr_v);
            uint8x16_t nxt_lf = vceqq_u8(nxt, lf_v);
            uint8x16_t v1 = vextq_u8(cur_lf, nxt_lf, 1);
            uint8x16_t v2 = vextq_u8(cur_cr, nxt_cr, 2);
            uint8x16_t v3 = vextq_u8(cur_lf, nxt_lf, 3);
            uint8x16_t m = vandq_u8(vandq_u8(cur_cr, v1), vandq_u8(v2, v3));
#if defined(__aarch64__)
            if (vmaxvq_u8(m) != 0) return buf + i + neon_first_match16(m);
#else
            uint64_t bits = neon_mask16_bits(m);
            if (bits != 0) return buf + i + (size_t)(__builtin_ctzll(bits) >> 2);
#endif
            cur_cr = nxt_cr;
            cur_lf = nxt_lf;
            i += 16;
        }
    }
    return scalar_find_crlfcrlf(buf + i, len - i);
}

static size_t neon_find_json_escape(const char *buf, size_t len) {
    if (!buf) return 0;
    size_t i = 0;
    const uint8x16_t ctrl_v = vdupq_n_u8(0x20u);
    const uint8x16_t quot_v = vdupq_n_u8((uint8_t)'"');
    const uint8x16_t bs_v = vdupq_n_u8((uint8_t)'\\');
#if defined(__aarch64__)
    while (i + 32 <= len) {
        uint8x16_t a = vld1q_u8((const uint8_t *)(buf + i));
        uint8x16_t b = vld1q_u8((const uint8_t *)(buf + i + 16));
        uint8x16_t ma =
            vorrq_u8(vcltq_u8(a, ctrl_v), vorrq_u8(vceqq_u8(a, quot_v), vceqq_u8(a, bs_v)));
        uint8x16_t mb =
            vorrq_u8(vcltq_u8(b, ctrl_v), vorrq_u8(vceqq_u8(b, quot_v), vceqq_u8(b, bs_v)));
        if (vmaxvq_u8(vorrq_u8(ma, mb)) != 0) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
            uint64_t ba = neon_mask16_bits(ma);
            if (ba != 0) return i + (size_t)(__builtin_ctzll(ba) >> 2);
            return i + 16 + (size_t)(__builtin_ctzll(neon_mask16_bits(mb)) >> 2);
#else
            if (vmaxvq_u8(ma) != 0) return i + neon_first_match16(ma);
            return i + 16 + neon_first_match16(mb);
#endif
        }
        i += 32;
    }
#endif
    while (i + 16 <= len) {
        uint8x16_t v = vld1q_u8((const uint8_t *)(buf + i));
        uint8x16_t m =
            vorrq_u8(vcltq_u8(v, ctrl_v), vorrq_u8(vceqq_u8(v, quot_v), vceqq_u8(v, bs_v)));
#if defined(__aarch64__)
        if (vmaxvq_u8(m) != 0) return i + neon_first_match16(m);
#else
        uint64_t bits = neon_mask16_bits(m);
        if (bits != 0) return i + (size_t)(__builtin_ctzll(bits) >> 2);
#endif
        i += 16;
    }
    for (; i < len; i++) {
        if (is_json_escape_byte((unsigned char)buf[i])) return i;
    }
    return len;
}

static void neon_ws_unmask(uint8_t *dst, const uint8_t *src, size_t len, const uint8_t mask[4],
                           size_t offset) {
    size_t i = 0;
    size_t m = offset & 3u;
    if (len >= 16) {
        uint8_t m16[16];
        for (size_t k = 0; k < 16; k++) m16[k] = mask[(m + k) & 3u];
        uint8x16_t mv = vld1q_u8(m16);
#if defined(__aarch64__)
        for (; i + 32 <= len; i += 32) {
            uint8x16_t v0 = vld1q_u8(src + i);
            uint8x16_t v1 = vld1q_u8(src + i + 16);
            vst1q_u8(dst + i, veorq_u8(v0, mv));
            vst1q_u8(dst + i + 16, veorq_u8(v1, mv));
        }
#endif
        for (; i + 16 <= len; i += 16) {
            uint8x16_t v = vld1q_u8(src + i);
            vst1q_u8(dst + i, veorq_u8(v, mv));
        }
    }
    for (; i < len; i++) {
        dst[i] = (uint8_t)(src[i] ^ mask[(m + i) & 3u]);
    }
}

const cwist_simd_ops_t cwist_simd_ops_neon = {
    .name = "neon",
    .find_char = neon_find_char,
    .find_crlfcrlf = neon_find_crlfcrlf,
    .find_json_escape = neon_find_json_escape,
    .ws_unmask = neon_ws_unmask,
};

#endif /* NEON */

/* --- Optional compile-time exotic vector backends (RVV, AltiVec, MSA) --- */

#if defined(CWIST_DISPATCH_HAVE_RVV)
static const char *rvv_find_char(const char *buf, size_t len, char c) {
    if (!buf || len == 0) return NULL;
    size_t i = 0;
    while (i < len) {
        size_t vl = __riscv_vsetvl_e8m1(len - i);
        vuint8m1_t chunk = __riscv_vle8_v_u8m1((const uint8_t *)(buf + i), vl);
        vbool8_t mask = __riscv_vmseq_vx_u8m1_b8(chunk, (uint8_t)c, vl);
        long first = __riscv_vfirst_m_b8(mask, vl);
        if (first >= 0) return buf + i + (size_t)first;
        i += vl;
    }
    return NULL;
}

static const char *rvv_find_crlfcrlf(const char *buf, size_t len) {
    if (!buf || len < 4) return NULL;
    size_t i = 0;
    while (len - i >= 4) {
        size_t vl = __riscv_vsetvl_e8m1(len - i - 3);
        if (vl == 0) break;
        vuint8m1_t v0 = __riscv_vle8_v_u8m1((const uint8_t *)(buf + i), vl);
        vuint8m1_t v1 = __riscv_vle8_v_u8m1((const uint8_t *)(buf + i + 1), vl);
        vuint8m1_t v2 = __riscv_vle8_v_u8m1((const uint8_t *)(buf + i + 2), vl);
        vuint8m1_t v3 = __riscv_vle8_v_u8m1((const uint8_t *)(buf + i + 3), vl);
        vbool8_t m = __riscv_vmand_mm_b8(__riscv_vmseq_vx_u8m1_b8(v0, (uint8_t)'\r', vl),
                                         __riscv_vmseq_vx_u8m1_b8(v1, (uint8_t)'\n', vl), vl);
        m = __riscv_vmand_mm_b8(m, __riscv_vmseq_vx_u8m1_b8(v2, (uint8_t)'\r', vl), vl);
        m = __riscv_vmand_mm_b8(m, __riscv_vmseq_vx_u8m1_b8(v3, (uint8_t)'\n', vl), vl);
        long first = __riscv_vfirst_m_b8(m, vl);
        if (first >= 0) return buf + i + (size_t)first;
        i += vl;
    }
    return scalar_find_crlfcrlf(buf + i, len - i);
}

static const cwist_simd_ops_t cwist_simd_ops_rvv = {
    .name = "rvv",
    .find_char = rvv_find_char,
    .find_crlfcrlf = rvv_find_crlfcrlf,
    .find_json_escape = scalar_find_json_escape,
    .ws_unmask = scalar_ws_unmask,
};
#elif defined(CWIST_DISPATCH_HAVE_ALTIVEC)
static const char *altivec_find_char(const char *buf, size_t len, char c) {
    if (!buf || len == 0) return NULL;
    size_t i = 0;
    __vector unsigned char target = vec_splats((unsigned char)c);
    while (i + 16 <= len) {
        __vector unsigned char chunk;
        memcpy(&chunk, buf + i, 16);
        if (vec_any_eq(chunk, target)) {
            for (size_t k = 0; k < 16; k++) {
                if (buf[i + k] == c) return buf + i + k;
            }
        }
        i += 16;
    }
    return (i < len) ? (const char *)memchr(buf + i, (int)(unsigned char)c, len - i) : NULL;
}

static const char *altivec_find_crlfcrlf(const char *buf, size_t len) {
    if (!buf || len < 4) return NULL;
    size_t i = 0;
    const __vector unsigned char cr_v = vec_splats((unsigned char)'\r');
    const __vector unsigned char lf_v = vec_splats((unsigned char)'\n');
    const __vector unsigned char zero_v = vec_splats((unsigned char)0);
    while (i + 16 + 3 <= len) {
        __vector unsigned char v0, v1, v2, v3;
        memcpy(&v0, buf + i, 16);
        memcpy(&v1, buf + i + 1, 16);
        memcpy(&v2, buf + i + 2, 16);
        memcpy(&v3, buf + i + 3, 16);
        __vector unsigned char m = vec_and(vec_and(vec_cmpeq(v0, cr_v), vec_cmpeq(v1, lf_v)),
                                           vec_and(vec_cmpeq(v2, cr_v), vec_cmpeq(v3, lf_v)));
        if (!vec_all_eq(m, zero_v)) {
            for (size_t k = 0; k < 16; k++) {
                if (buf[i + k] == '\r' && buf[i + k + 1] == '\n' && buf[i + k + 2] == '\r' &&
                    buf[i + k + 3] == '\n')
                    return buf + i + k;
            }
        }
        i += 16;
    }
    return scalar_find_crlfcrlf(buf + i, len - i);
}

static const cwist_simd_ops_t cwist_simd_ops_altivec = {
    .name = "altivec",
    .find_char = altivec_find_char,
    .find_crlfcrlf = altivec_find_crlfcrlf,
    .find_json_escape = scalar_find_json_escape,
    .ws_unmask = scalar_ws_unmask,
};
#elif defined(CWIST_DISPATCH_HAVE_MSA)
static const char *msa_find_char(const char *buf, size_t len, char c) {
    if (!buf || len == 0) return NULL;
    size_t i = 0;
    v16u8 target = (v16u8)__builtin_msa_fill_b((unsigned char)c);
    while (i + 16 <= len) {
        v16u8 chunk;
        memcpy(&chunk, buf + i, 16);
        v16u8 cmp = (v16u8)__builtin_msa_ceq_b((v16i8)chunk, (v16i8)target);
        if (__builtin_msa_bnz_b(cmp)) {
            for (size_t k = 0; k < 16; k++) {
                if (buf[i + k] == c) return buf + i + k;
            }
        }
        i += 16;
    }
    return (i < len) ? (const char *)memchr(buf + i, (int)(unsigned char)c, len - i) : NULL;
}

static const char *msa_find_crlfcrlf(const char *buf, size_t len) {
    if (!buf || len < 4) return NULL;
    size_t i = 0;
    v16u8 cr_v = (v16u8)__builtin_msa_fill_b((unsigned char)'\r');
    v16u8 lf_v = (v16u8)__builtin_msa_fill_b((unsigned char)'\n');
    while (i + 16 + 3 <= len) {
        v16u8 v0, v1, v2, v3;
        memcpy(&v0, buf + i, 16);
        memcpy(&v1, buf + i + 1, 16);
        memcpy(&v2, buf + i + 2, 16);
        memcpy(&v3, buf + i + 3, 16);
        v16u8 m = (v16u8)__builtin_msa_and_v(
            __builtin_msa_and_v(__builtin_msa_ceq_b((v16i8)v0, (v16i8)cr_v),
                                __builtin_msa_ceq_b((v16i8)v1, (v16i8)lf_v)),
            __builtin_msa_and_v(__builtin_msa_ceq_b((v16i8)v2, (v16i8)cr_v),
                                __builtin_msa_ceq_b((v16i8)v3, (v16i8)lf_v)));
        if (__builtin_msa_bnz_b(m)) {
            for (size_t k = 0; k < 16; k++) {
                if (buf[i + k] == '\r' && buf[i + k + 1] == '\n' && buf[i + k + 2] == '\r' &&
                    buf[i + k + 3] == '\n')
                    return buf + i + k;
            }
        }
        i += 16;
    }
    return scalar_find_crlfcrlf(buf + i, len - i);
}

static const cwist_simd_ops_t cwist_simd_ops_msa = {
    .name = "msa",
    .find_char = msa_find_char,
    .find_crlfcrlf = msa_find_crlfcrlf,
    .find_json_escape = scalar_find_json_escape,
    .ws_unmask = scalar_ws_unmask,
};
#endif

/* --- Runtime CPU feature detection & lock-free dispatch pointer --- */

static const cwist_simd_ops_t *select_best_ops(void) {
#if defined(CWIST_DISPATCH_HAVE_AVX2_BUILTIN)
    return &cwist_simd_ops_avx2;
#elif defined(CWIST_DISPATCH_HAVE_AVX2_TARGET)
    __builtin_cpu_init();
    if (__builtin_cpu_supports("avx2")) return &cwist_simd_ops_avx2;
    return &cwist_simd_ops_sse2;
#elif defined(CWIST_DISPATCH_HAVE_SSE2)
    return &cwist_simd_ops_sse2;
#elif defined(CWIST_DISPATCH_HAVE_NEON)
#if defined(__linux__) && defined(__arm__) && !defined(__aarch64__) && defined(HWCAP_NEON)
    if (getauxval(AT_HWCAP) & HWCAP_NEON) return &cwist_simd_ops_neon;
#if defined(__SIZEOF_POINTER__) && __SIZEOF_POINTER__ == 8
    return &cwist_simd_ops_swar;
#else
    return &cwist_simd_ops_scalar;
#endif
#else
    return &cwist_simd_ops_neon;
#endif
#elif defined(CWIST_DISPATCH_HAVE_RVV)
    return &cwist_simd_ops_rvv;
#elif defined(CWIST_DISPATCH_HAVE_ALTIVEC)
    return &cwist_simd_ops_altivec;
#elif defined(CWIST_DISPATCH_HAVE_MSA)
    return &cwist_simd_ops_msa;
#elif defined(__SIZEOF_POINTER__) && __SIZEOF_POINTER__ == 8
    return &cwist_simd_ops_swar;
#else
    return &cwist_simd_ops_scalar;
#endif
}

static _Atomic(const cwist_simd_ops_t *) g_active_ops = NULL;

const cwist_simd_ops_t *cwist_simd_get_ops(void) {
    const cwist_simd_ops_t *ops = atomic_load_explicit(&g_active_ops, memory_order_acquire);
    if (__builtin_expect(ops != NULL, 1)) return ops;
    ops = select_best_ops();
    atomic_store_explicit(&g_active_ops, ops, memory_order_release);
    return ops;
}

size_t cwist_simd_list_backends(const cwist_simd_ops_t **out, size_t max_out) {
    size_t n = 0;
    if (n < max_out) out[n++] = &cwist_simd_ops_scalar;
#if defined(__SIZEOF_POINTER__) && __SIZEOF_POINTER__ == 8
    if (n < max_out) out[n++] = &cwist_simd_ops_swar;
#endif
#if defined(CWIST_DISPATCH_HAVE_SSE2)
    if (n < max_out) out[n++] = &cwist_simd_ops_sse2;
#endif
#if defined(CWIST_DISPATCH_HAVE_AVX2)
#if defined(CWIST_DISPATCH_HAVE_AVX2_BUILTIN)
    if (n < max_out) out[n++] = &cwist_simd_ops_avx2;
#else
    __builtin_cpu_init();
    if (__builtin_cpu_supports("avx2") && n < max_out) out[n++] = &cwist_simd_ops_avx2;
#endif
#endif
#if defined(CWIST_DISPATCH_HAVE_NEON)
#if defined(__linux__) && defined(__arm__) && !defined(__aarch64__) && defined(HWCAP_NEON)
    if ((getauxval(AT_HWCAP) & HWCAP_NEON) && n < max_out) out[n++] = &cwist_simd_ops_neon;
#else
    if (n < max_out) out[n++] = &cwist_simd_ops_neon;
#endif
#endif
#if defined(CWIST_DISPATCH_HAVE_RVV)
    if (n < max_out) out[n++] = &cwist_simd_ops_rvv;
#elif defined(CWIST_DISPATCH_HAVE_ALTIVEC)
    if (n < max_out) out[n++] = &cwist_simd_ops_altivec;
#elif defined(CWIST_DISPATCH_HAVE_MSA)
    if (n < max_out) out[n++] = &cwist_simd_ops_msa;
#endif
    return n;
}
