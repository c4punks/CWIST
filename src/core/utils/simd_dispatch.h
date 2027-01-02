#ifndef __CWIST_SIMD_DISPATCH_H__
#define __CWIST_SIMD_DISPATCH_H__

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Runtime-dispatched SIMD kernel table (pure C reference + ISA backends).
 *
 * Callers normally go through the inline wrappers in simd_parser.h or
 * cwist_simd_get_ops(). Every backend is required to produce bit-exact output
 * matching cwist_simd_ops_scalar (verified by tests/test_simd_checkasm.c).
 */
typedef struct cwist_simd_ops {
    const char *name;
    const char *(*find_char)(const char *buf, size_t len, char c);
    const char *(*find_crlfcrlf)(const char *buf, size_t len);
    size_t (*find_json_escape)(const char *buf, size_t len);
    void (*ws_unmask)(uint8_t *dst, const uint8_t *src, size_t len, const uint8_t mask[4],
                      size_t offset);
} cwist_simd_ops_t;

/** @brief Return the best runtime-detected kernel table for the current CPU. */
const cwist_simd_ops_t *cwist_simd_get_ops(void);

/** @brief Return all compiled-in backends (for checkasm and benchmarks). */
size_t cwist_simd_list_backends(const cwist_simd_ops_t **out, size_t max_out);

/* Always-available pure C reference implementation. */
extern const cwist_simd_ops_t cwist_simd_ops_scalar;

#if defined(__SIZEOF_POINTER__) && __SIZEOF_POINTER__ == 8
extern const cwist_simd_ops_t cwist_simd_ops_swar;
#endif

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#if defined(__SSE2__) || defined(_M_AMD64) || defined(_M_X64)
extern const cwist_simd_ops_t cwist_simd_ops_sse2;
#endif
#if defined(__AVX2__) || ((defined(__x86_64__) || defined(_M_X64)) && \
                          (defined(__GNUC__) || defined(__clang__)))
extern const cwist_simd_ops_t cwist_simd_ops_avx2;
#endif
#endif

#if defined(__ARM_NEON) || defined(__ARM_NEON__) || defined(__aarch64__)
extern const cwist_simd_ops_t cwist_simd_ops_neon;
#endif

#ifdef __cplusplus
}
#endif

#endif /* __CWIST_SIMD_DISPATCH_H__ */
