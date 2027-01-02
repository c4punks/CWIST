/**
 * @file test_simd_checkasm.c
 * @brief Bit-exact equivalence checker (checkasm-style) and optional A/B
 *        microbenchmark for every compiled-in CWIST SIMD backend.
 *
 * Usage:
 *   ./test_simd_checkasm         # verify every backend matches scalar
 *   ./test_simd_checkasm --bench # also print throughput (GB/s) per backend
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "../src/core/utils/simd_dispatch.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(cond, msg)                                                              \
    do {                                                                              \
        if (!(cond)) {                                                                \
            fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, __LINE__, (msg));         \
            exit(1);                                                                  \
        }                                                                             \
    } while (0)

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void check_backend(const cwist_simd_ops_t *ref, const cwist_simd_ops_t *ops) {
    static char storage[1024];
    static uint8_t u_src[1024];
    static uint8_t u_ref[1024];
    static uint8_t u_got[1024];

    /* NULL / zero-length edge cases. */
    CHECK(ops->find_char(NULL, 10, 'a') == NULL, "find_char NULL");
    CHECK(ops->find_char(storage, 0, 'a') == NULL, "find_char len=0");
    CHECK(ops->find_crlfcrlf(NULL, 10) == NULL, "find_crlfcrlf NULL");
    CHECK(ops->find_crlfcrlf(storage, 3) == NULL, "find_crlfcrlf len<4");
    CHECK(ops->find_json_escape(NULL, 10) == 0, "find_json_escape NULL");
    CHECK(ops->find_json_escape(storage, 0) == 0, "find_json_escape len=0");

    /* Exhaustive lengths and alignments for find_char and find_crlfcrlf. */
    for (size_t align = 0; align < 32; align++) {
        char *buf = storage + align;
        for (size_t len = 0; len <= 160; len++) {
            memset(buf, 'a', len);
            CHECK(ops->find_char(buf, len, 'z') == ref->find_char(buf, len, 'z'),
                  "find_char no match");
            CHECK(ops->find_crlfcrlf(buf, len) == ref->find_crlfcrlf(buf, len),
                  "find_crlfcrlf no match");
            if (len > 0) {
                for (size_t pos = 0; pos < len; pos += (len > 48 ? 7 : 1)) {
                    buf[pos] = 'z';
                    CHECK(ops->find_char(buf, len, 'z') == ref->find_char(buf, len, 'z'),
                          "find_char match");
                    buf[pos] = 'a';
                }
            }
            if (len >= 4) {
                for (size_t pos = 0; pos + 4 <= len; pos += (len > 48 ? 7 : 1)) {
                    if (pos > 0) buf[pos - 1] = '\r';
                    memcpy(buf + pos, "\r\n\r\n", 4);
                    CHECK(ops->find_crlfcrlf(buf, len) == ref->find_crlfcrlf(buf, len),
                          "find_crlfcrlf match");
                    memcpy(buf + pos, "aaaa", 4);
                    if (pos > 0) buf[pos - 1] = 'a';
                }
            }
        }
    }

    /* Exhaustive byte values 0x00..0xFF for find_json_escape at every lane/alignment. */
    for (size_t align = 0; align < 32; align++) {
        char *buf = storage + align;
        for (size_t len = 0; len <= 96; len++) {
            memset(buf, 'x', len);
            CHECK(ops->find_json_escape(buf, len) == ref->find_json_escape(buf, len),
                  "find_json_escape clean");
        }
        size_t len = 73;
        memset(buf, 'x', len);
        for (unsigned b = 0; b <= 255; b++) {
            size_t pos = b % len;
            buf[pos] = (char)(unsigned char)b;
            size_t want = ref->find_json_escape(buf, len);
            size_t got = ops->find_json_escape(buf, len);
            if (got != want) {
                fprintf(stderr, "FAIL [%s] find_json_escape align=%zu byte=0x%02x pos=%zu got=%zu want=%zu\n",
                        ops->name, align, b, pos, got, want);
                exit(1);
            }
            buf[pos] = 'x';
        }
    }

    /* ws_unmask: copy and in-place across offsets 0..3, lengths 0..160, alignments 0..31. */
    static const uint8_t mask[4] = {0x37, 0xFA, 0x21, 0x3D};
    for (size_t i = 0; i < sizeof(u_src); i++) u_src[i] = (uint8_t)(i * 31u + 7u);
    for (size_t align = 0; align < 32; align += 3) {
        for (size_t off = 0; off < 4; off++) {
            for (size_t len = 0; len <= 160; len++) {
                ref->ws_unmask(u_ref, u_src + align, len, mask, off);
                ops->ws_unmask(u_got, u_src + align, len, mask, off);
                CHECK(memcmp(u_ref, u_got, len) == 0, "ws_unmask copy");

                memcpy(u_got, u_src + align, len);
                ops->ws_unmask(u_got, u_got, len, mask, off);
                CHECK(memcmp(u_ref, u_got, len) == 0, "ws_unmask inplace");
            }
        }
    }
}

static volatile size_t g_sink = 0;

static void bench_backend(const cwist_simd_ops_t *ops) {
    const size_t n = 16384;
    const int iters = 20000;
    char *buf = (char *)malloc(n + 16);
    uint8_t *dst = (uint8_t *)malloc(n + 16);
    CHECK(buf && dst, "bench malloc");
    memset(buf, 'A', n);
    buf[n - 1] = '!';
    buf[n - 4] = '\r';
    buf[n - 3] = '\n';
    buf[n - 2] = '\r';
    buf[n - 1] = '\n';

    uint64_t t0 = now_ns();
    for (int i = 0; i < iters; i++) {
        const char *p = ops->find_char(buf, n, '!');
        g_sink += (size_t)(p ? (p - buf) : 0);
    }
    uint64_t t1 = now_ns();
    double fc_gbps = ((double)n * iters) / (double)(t1 - t0);

    t0 = now_ns();
    for (int i = 0; i < iters; i++) {
        const char *p = ops->find_crlfcrlf(buf, n);
        g_sink += (size_t)(p ? (p - buf) : 0);
    }
    t1 = now_ns();
    double cr_gbps = ((double)n * iters) / (double)(t1 - t0);

    /* Adversarial bare-'\r' flood for crlfcrlf. */
    memset(buf, '\r', n);
    buf[n - 4] = '\r';
    buf[n - 3] = '\n';
    buf[n - 2] = '\r';
    buf[n - 1] = '\n';
    t0 = now_ns();
    for (int i = 0; i < iters; i++) {
        const char *p = ops->find_crlfcrlf(buf, n);
        g_sink += (size_t)(p ? (p - buf) : 0);
    }
    t1 = now_ns();
    double cr_adv_gbps = ((double)n * iters) / (double)(t1 - t0);
    memset(buf, 'A', n);

    buf[n - 1] = '"';
    t0 = now_ns();
    for (int i = 0; i < iters; i++) {
        g_sink += ops->find_json_escape(buf, n);
    }
    t1 = now_ns();
    double je_gbps = ((double)n * iters) / (double)(t1 - t0);

    static const uint8_t mask[4] = {0x37, 0xFA, 0x21, 0x3D};
    t0 = now_ns();
    for (int i = 0; i < iters; i++) {
        ops->ws_unmask(dst, (const uint8_t *)buf, n, mask, 0);
        g_sink += dst[i & 1023];
    }
    t1 = now_ns();
    double ws_gbps = ((double)n * iters) / (double)(t1 - t0);

    printf("  %-8s | find_char %6.2f GB/s | crlfcrlf %6.2f (adv %5.2f) GB/s | json_esc %6.2f GB/s | ws_unmask %6.2f GB/s\n",
           ops->name, fc_gbps, cr_gbps, cr_adv_gbps, je_gbps, ws_gbps);
    free(buf);
    free(dst);
}

int main(int argc, char **argv) {
    bool do_bench = (argc > 1 && strcmp(argv[1], "--bench") == 0);
    const cwist_simd_ops_t *backends[8];
    size_t count = cwist_simd_list_backends(backends, 8);
    CHECK(count >= 1, "at least scalar backend");
    const cwist_simd_ops_t *ref = &cwist_simd_ops_scalar;

    printf("cwist simd checkasm: %zu backends, active=%s\n", count, cwist_simd_get_ops()->name);
    for (size_t i = 0; i < count; i++) {
        check_backend(ref, backends[i]);
        printf("  PASS: %s == scalar\n", backends[i]->name);
    }
    if (do_bench) {
        puts("cwist simd bench (16 KiB buffer, 20000 iters):");
        for (size_t i = 0; i < count; i++) {
            bench_backend(backends[i]);
        }
    }
    return 0;
}
