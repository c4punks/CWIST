/**
 * @file compress.c
 * @brief Compression middleware and built-in zlib/brotli/zstd backends.
 */

#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/compress.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/net/http/http.h>
#include <zlib.h>
#include <brotli/encode.h>
#include <zstd.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include "../../net/http/async_internal.h"

#define CWIST_MAX_BACKENDS 8
#define CWIST_COMPRESS_MAX_CFGS 16

static pthread_mutex_t g_compress_lock = PTHREAD_MUTEX_INITIALIZER;
static const cwist_compress_backend *g_backends[CWIST_MAX_BACKENDS];
static int g_backend_count = 0;
static _Atomic size_t g_compress_min_size = 0;

typedef struct {
    size_t min_body_size;
} cwist_compress_config_t;

/**
 * @brief Register a compression backend for use by the middleware.
 * @param backend Backend to append to the registry. Ignored if NULL or if the
 *                registry is already full (CWIST_MAX_BACKENDS entries).
 */
void cwist_compress_register_backend(const cwist_compress_backend *backend) {
    if (!backend) return;
    pthread_mutex_lock(&g_compress_lock);
    if (g_backend_count < CWIST_MAX_BACKENDS) {
        g_backends[g_backend_count++] = backend;
    }
    pthread_mutex_unlock(&g_compress_lock);
}

/**
 * @brief Remove all registered compression backends.
 */
void cwist_compress_unregister_all(void) {
    pthread_mutex_lock(&g_compress_lock);
    g_backend_count = 0;
    pthread_mutex_unlock(&g_compress_lock);
}

/* --- zlib/gzip backend --- */

/**
 * @brief Initialize a gzip (zlib deflate with gzip wrapper) stream.
 * @param state Out param receiving the allocated stream on success.
 * @retval 0 on success, with *state set.
 * @retval -1 on allocation or deflateInit2 failure (state is freed).
 */
static int zlib_gzip_init(void **state) {
    z_stream *zs = (z_stream *)calloc(1, sizeof(z_stream));
    if (!zs) return -1;
    if (deflateInit2(zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) !=
        Z_OK) {
        free(zs);
        return -1;
    }
    *state = zs;
    return 0;
}

/**
 * @brief Initialize a raw deflate (zlib) stream.
 * @param state Out param receiving the allocated stream on success.
 * @retval 0 on success, with *state set.
 * @retval -1 on allocation or deflateInit2 failure (state is freed).
 */
static int zlib_deflate_init(void **state) {
    z_stream *zs = (z_stream *)calloc(1, sizeof(z_stream));
    if (!zs) return -1;
    if (deflateInit2(zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        free(zs);
        return -1;
    }
    *state = zs;
    return 0;
}

/**
 * @brief Compress one body chunk through a zlib stream.
 * @param state zlib stream initialized by zlib_*_init.
 * @param in Input chunk.
 * @param in_len Length of @p in.
 * @param out Output buffer.
 * @param in,out out_len On entry, capacity of @p out; on success, bytes written.
 * @param flush Non-zero when this is the final chunk of the body.
 * @retval 0 on success.
 * @retval -1 if the chunk was only partially consumed or the stream errored.
 */
static int zlib_compress(void *state, const char *in, size_t in_len, char *out, size_t *out_len,
                         int flush) {
    if (in_len > UINT_MAX || *out_len > UINT_MAX) return -1;
    z_stream *zs = (z_stream *)state;
    zs->next_in = (Bytef *)in;
    zs->avail_in = (uInt)in_len;
    zs->next_out = (Bytef *)out;
    zs->avail_out = (uInt)(*out_len);
    int rc = deflate(zs, flush ? Z_FINISH : Z_NO_FLUSH);
    /* All-or-nothing: the caller advances the input by the full chunk, so a
     * partially consumed chunk would silently drop the tail of the body.
     * Report an error instead; the middleware then serves the body
     * uncompressed. */
    if (flush) {
        if (rc != Z_STREAM_END) return -1;
    } else {
        if (rc != Z_OK || zs->avail_in != 0) return -1;
    }
    *out_len = (size_t)(*out_len - zs->avail_out);
    return 0;
}

/**
 * @brief Emit the zlib stream trailer (final bytes) and verify completion.
 * @param state zlib stream.
 * @param out Output buffer for the trailing bytes.
 * @param in,out out_len On entry, capacity of @p out; on success, bytes written.
 * @retval 0 on success.
 * @retval -1 if the stream did not end (e.g. trailer did not fit).
 */
static int zlib_finish(void *state, char *out, size_t *out_len) {
    if (!state || !out || !out_len || *out_len > UINT_MAX) return -1;
    z_stream *zs = (z_stream *)state;
    zs->next_in = NULL;
    zs->avail_in = 0;
    zs->next_out = (Bytef *)out;
    zs->avail_out = (uInt)(*out_len);
    int rc = deflate(zs, Z_FINISH);
    /* Z_BUF_ERROR here means the trailer did not fit; accepting it would
     * emit a truncated gzip stream. */
    if (rc != Z_STREAM_END) return -1;
    *out_len = (size_t)(*out_len - zs->avail_out);
    return 0;
}

/**
 * @brief Free a zlib stream and its resources. Safe on NULL.
 * @param state Stream allocated by zlib_*_init.
 */
static void zlib_cleanup(void *state) {
    z_stream *zs = (z_stream *)state;
    if (zs) {
        deflateEnd(zs);
        free(zs);
    }
}

static const cwist_compress_backend cwist_backend_gzip = {
    .encoding_name = "gzip",
    .init = zlib_gzip_init,
    .compress = zlib_compress,
    .finish = zlib_finish,
    .cleanup = zlib_cleanup,
};

static const cwist_compress_backend cwist_backend_deflate = {
    .encoding_name = "deflate",
    .init = zlib_deflate_init,
    .compress = zlib_compress,
    .finish = zlib_finish,
    .cleanup = zlib_cleanup,
};

/**
 * @brief Get the built-in gzip backend.
 * @return Pointer to the static gzip backend descriptor.
 */
const cwist_compress_backend *cwist_compress_backend_gzip(void) {
    return &cwist_backend_gzip;
}

/**
 * @brief Get the built-in deflate backend.
 * @return Pointer to the static deflate backend descriptor.
 */
const cwist_compress_backend *cwist_compress_backend_deflate(void) {
    return &cwist_backend_deflate;
}

/* --- Brotli backend --- */

typedef struct {
    char *accum;       /**< Input accumulated across non-flush calls. */
    size_t accum_len;
    size_t accum_cap;
    char *out;         /**< Compressed output buffer. */
    size_t out_len;
    size_t out_pos;
} cwist_brotli_state_t;

/**
 * @brief Allocate a Brotli backend state.
 * @param state Out param receiving the allocated state on success.
 * @retval 0 on success, with *state set.
 * @retval -1 on allocation failure.
 */
static int brotli_init(void **state) {
    cwist_brotli_state_t *bs = (cwist_brotli_state_t *)calloc(1, sizeof(*bs));
    if (!bs) return -1;
    *state = bs;
    return 0;
}

/**
 * @brief Grow the input accumulation buffer if it cannot hold @p need more bytes.
 * @param bs Brotli state.
 * @param need Additional bytes that must fit in the accumulator.
 * @retval 0 if the accumulator has capacity for @p need more bytes.
 * @retval -1 if @p bs is NULL or reallocation failed (state unchanged on failure).
 */
static int brotli_ensure_accum(cwist_brotli_state_t *bs, size_t need) {
    if (!bs) return -1;
    if (need > SIZE_MAX - bs->accum_len) return -1;
    size_t required = bs->accum_len + need;
    if (required > bs->accum_cap) {
        size_t new_cap = bs->accum_cap ? bs->accum_cap : 4096;
        while (new_cap < required) {
            if (new_cap > SIZE_MAX / 2) {
                new_cap = required;
                break;
            }
            new_cap *= 2;
        }
        char *tmp = (char *)realloc(bs->accum, new_cap);
        if (!tmp) return -1;
        bs->accum = tmp;
        bs->accum_cap = new_cap;
    }
    return 0;
}

/* Default quality for responses compressed on the request path (#1581).
 * BROTLI_DEFAULT_QUALITY is 11, the maximum: on 1 MiB of C source it cost
 * about 2.9 s of CPU against about 50 ms at 5, for every such response. */
#define CWIST_BROTLI_RESPONSE_QUALITY 5

/** Brotli quality: CWIST_COMPRESS_BROTLI_QUALITY (0-11), read once. */
static int brotli_quality(void) {
    static _Atomic int cached = -1;
    int q = atomic_load_explicit(&cached, memory_order_relaxed);
    if (q < 0) {
        q = CWIST_BROTLI_RESPONSE_QUALITY;
        const char *env = getenv("CWIST_COMPRESS_BROTLI_QUALITY");
        if (env && *env) {
            char *end = NULL;
            long v = strtol(env, &end, 10);
            if (end && *end == '\0' && v >= BROTLI_MIN_QUALITY && v <= BROTLI_MAX_QUALITY)
                q = (int)v;
        }
        atomic_store_explicit(&cached, q, memory_order_relaxed);
    }
    return q;
}

/**
 * @brief Compress one body chunk with Brotli.
 *
 * Without flush, input is appended to an internal accumulator and no output is
 * produced. With flush, the accumulated input plus the final chunk is
 * compressed into an internal buffer, and as much of the result as fits is
 * copied to @p out; the remainder is drained via brotli_finish().
 *
 * @param state Brotli state.
 * @param in Input chunk (may be NULL when nothing new to add).
 * @param in_len Length of @p in.
 * @param out Caller output buffer.
 * @param in,out out_len On entry, capacity of @p out; on success, bytes copied.
 * @param flush Non-zero for the final chunk of the body.
 * @retval 0 on success.
 * @retval -1 on invalid arguments or allocation/compression failure.
 */
static int brotli_compress(void *state, const char *in, size_t in_len, char *out, size_t *out_len,
                           int flush) {
    cwist_brotli_state_t *bs = (cwist_brotli_state_t *)state;
    if (!bs || !out || !out_len) return -1;

    if (!flush) {
        if (in_len == 0) {
            *out_len = 0;
            return 0;
        }
        if (brotli_ensure_accum(bs, in_len) != 0) return -1;
        memcpy(bs->accum + bs->accum_len, in, in_len);
        bs->accum_len += in_len;
        *out_len = 0;
        return 0;
    }

    /* On flush, compress accumulated input plus the final chunk. */
    if (in_len > SIZE_MAX - bs->accum_len) return -1;
    size_t total_in_len = bs->accum_len + in_len;
    const uint8_t *total_in = NULL;
    uint8_t *merged = NULL;
    if (bs->accum_len > 0) {
        merged = (uint8_t *)malloc(total_in_len);
        if (!merged) return -1;
        if (bs->accum_len > 0) memcpy(merged, bs->accum, bs->accum_len);
        if (in_len > 0) memcpy(merged + bs->accum_len, in, in_len);
        total_in = merged;
    } else {
        total_in = (const uint8_t *)in;
    }

    size_t encoded_size = BrotliEncoderMaxCompressedSize(total_in_len);
    if (encoded_size == 0) {
        free(merged);
        return -1;
    }

    uint8_t *encoded = (uint8_t *)malloc(encoded_size);
    if (!encoded) {
        free(merged);
        return -1;
    }

    if (!BrotliEncoderCompress(brotli_quality(), BROTLI_DEFAULT_WINDOW, BROTLI_DEFAULT_MODE,
                               total_in_len, total_in, &encoded_size, encoded)) {
        free(encoded);
        free(merged);
        return -1;
    }

    free(merged);
    bs->accum_len = 0;

    /* Replace any previous output buffer with the new one. */
    free(bs->out);
    bs->out = (char *)encoded;
    bs->out_len = encoded_size;
    bs->out_pos = 0;

    size_t to_copy = encoded_size;
    if (to_copy > *out_len) to_copy = *out_len;
    if (to_copy > 0 && out) memcpy(out, encoded, to_copy);
    bs->out_pos = to_copy;
    *out_len = to_copy;
    return 0;
}

/**
 * @brief Drain remaining compressed output from the internal buffer.
 * @param state Brotli state.
 * @param out Caller output buffer.
 * @param in,out out_len On entry, capacity of @p out; on success, bytes copied.
 * @retval 0 on success (including when the internal buffer is fully drained).
 * @retval -1 on invalid arguments.
 */
static int brotli_finish(void *state, char *out, size_t *out_len) {
    cwist_brotli_state_t *bs = (cwist_brotli_state_t *)state;
    if (!bs || !out || !out_len) return -1;
    size_t remaining = bs->out_len - bs->out_pos;
    size_t to_copy = remaining;
    if (to_copy > *out_len) to_copy = *out_len;
    if (to_copy > 0) memcpy(out, bs->out + bs->out_pos, to_copy);
    bs->out_pos += to_copy;
    *out_len = to_copy;
    return 0;
}

/**
 * @brief Free a Brotli state and all its buffers. Safe on NULL.
 * @param state Brotli state allocated by brotli_init.
 */
static void brotli_cleanup(void *state) {
    cwist_brotli_state_t *bs = (cwist_brotli_state_t *)state;
    if (!bs) return;
    free(bs->accum);
    free(bs->out);
    free(bs);
}

static const cwist_compress_backend cwist_backend_brotli = {
    .encoding_name = "br",
    .init = brotli_init,
    .compress = brotli_compress,
    .finish = brotli_finish,
    .cleanup = brotli_cleanup,
};

/**
 * @brief Get the built-in Brotli backend.
 * @return Pointer to the static Brotli backend descriptor.
 */
const cwist_compress_backend *cwist_compress_backend_brotli(void) {
    return &cwist_backend_brotli;
}

/* --- Zstandard (zstd) backend --- */

typedef struct {
    ZSTD_CStream *cstream;
    char *accum;
    size_t accum_len;
    size_t accum_cap;
    char *out;
    size_t out_len;
    size_t out_pos;
} cwist_zstd_state_t;

/**
 * @brief Allocate and initialize a zstd backend state (compression stream).
 * @param state Out param receiving the allocated state on success.
 * @retval 0 on success, with *state set.
 * @retval -1 on allocation or stream initialization failure (resources freed).
 */
static int zstd_init(void **state) {
    cwist_zstd_state_t *zs = (cwist_zstd_state_t *)calloc(1, sizeof(*zs));
    if (!zs) return -1;
    zs->cstream = ZSTD_createCStream();
    if (!zs->cstream) {
        free(zs);
        return -1;
    }
    size_t rc = ZSTD_initCStream(zs->cstream, ZSTD_CLEVEL_DEFAULT);
    if (ZSTD_isError(rc)) {
        ZSTD_freeCStream(zs->cstream);
        free(zs);
        return -1;
    }
    *state = zs;
    return 0;
}

/**
 * @brief Grow the input accumulation buffer if it cannot hold @p need more bytes.
 * @param zs zstd state.
 * @param need Additional bytes that must fit in the accumulator.
 * @retval 0 if the accumulator has capacity for @p need more bytes.
 * @retval -1 if reallocation failed (state unchanged on failure).
 */
static int zstd_ensure_accum(cwist_zstd_state_t *zs, size_t need) {
    if (!zs) return -1;
    if (need > SIZE_MAX - zs->accum_len) return -1;
    size_t required = zs->accum_len + need;
    if (required > zs->accum_cap) {
        size_t new_cap = zs->accum_cap ? zs->accum_cap : 4096;
        while (new_cap < required) {
            if (new_cap > SIZE_MAX / 2) {
                new_cap = required;
                break;
            }
            new_cap *= 2;
        }
        char *tmp = (char *)realloc(zs->accum, new_cap);
        if (!tmp) return -1;
        zs->accum = tmp;
        zs->accum_cap = new_cap;
    }
    return 0;
}

/**
 * @brief Compress one body chunk with zstd.
 *
 * Without flush, input is appended to an internal accumulator and no output is
 * produced. With flush, the accumulated input plus the final chunk is
 * compressed into an internal buffer, and as much of the result as fits is
 * copied to @p out; the remainder is drained via zstd_finish().
 *
 * @param state zstd state.
 * @param in Input chunk (may be NULL when nothing new to add).
 * @param in_len Length of @p in.
 * @param out Caller output buffer.
 * @param in,out out_len On entry, capacity of @p out; on success, bytes copied.
 * @param flush Non-zero for the final chunk of the body.
 * @retval 0 on success.
 * @retval -1 on invalid arguments or allocation/compression failure.
 */
static int zstd_compress(void *state, const char *in, size_t in_len, char *out, size_t *out_len,
                         int flush) {
    cwist_zstd_state_t *zs = (cwist_zstd_state_t *)state;
    if (!zs || !out || !out_len) return -1;

    if (!flush) {
        if (in_len == 0) {
            *out_len = 0;
            return 0;
        }
        if (zstd_ensure_accum(zs, in_len) != 0) return -1;
        memcpy(zs->accum + zs->accum_len, in, in_len);
        zs->accum_len += in_len;
        *out_len = 0;
        return 0;
    }

    if (in_len > SIZE_MAX - zs->accum_len) return -1;
    size_t total_in_len = zs->accum_len + in_len;
    char *total_in = (char *)malloc(total_in_len > 0 ? total_in_len : 1);
    if (!total_in) return -1;
    if (zs->accum_len > 0) memcpy(total_in, zs->accum, zs->accum_len);
    if (in_len > 0) memcpy(total_in + zs->accum_len, in, in_len);

    size_t out_cap = ZSTD_compressBound(total_in_len);
    if (out_cap < 64) out_cap = 64;
    char *out_buf = (char *)malloc(out_cap);
    if (!out_buf) {
        free(total_in);
        return -1;
    }

    ZSTD_inBuffer ib = {total_in, total_in_len, 0};
    size_t out_pos = 0;
    for (;;) {
        if (out_pos == out_cap) {
            if (out_cap > SIZE_MAX / 2) {
                ZSTD_CCtx_reset(zs->cstream, ZSTD_reset_session_only);
                free(out_buf);
                free(total_in);
                return -1;
            }
            size_t next_cap = out_cap * 2;
            char *grown = (char *)realloc(out_buf, next_cap);
            if (!grown) {
                ZSTD_CCtx_reset(zs->cstream, ZSTD_reset_session_only);
                free(out_buf);
                free(total_in);
                return -1;
            }
            out_buf = grown;
            out_cap = next_cap;
        }
        ZSTD_outBuffer ob = {out_buf + out_pos, out_cap - out_pos, 0};
        size_t rc = ZSTD_compressStream2(zs->cstream, &ob, &ib, ZSTD_e_end);
        out_pos += ob.pos;
        if (ZSTD_isError(rc)) {
            ZSTD_CCtx_reset(zs->cstream, ZSTD_reset_session_only);
            free(out_buf);
            free(total_in);
            return -1;
        }
        if (rc == 0) break;
    }
    free(total_in);

    zs->accum_len = 0;
    free(zs->out);
    zs->out = out_buf;
    zs->out_len = out_pos;
    zs->out_pos = 0;

    size_t to_copy = (out_pos < *out_len) ? out_pos : *out_len;
    memcpy(out, out_buf, to_copy);
    zs->out_pos = to_copy;
    *out_len = to_copy;
    return 0;
}

/**
 * @brief Drain remaining compressed output from the internal buffer.
 * @param state zstd state.
 * @param out Caller output buffer.
 * @param in,out out_len On entry, capacity of @p out; on success, bytes copied.
 * @retval 0 on success (including when the internal buffer is fully drained).
 * @retval -1 on invalid arguments.
 */
static int zstd_finish(void *state, char *out, size_t *out_len) {
    cwist_zstd_state_t *zs = (cwist_zstd_state_t *)state;
    if (!zs || !out || !out_len) return -1;
    size_t remaining = zs->out_len - zs->out_pos;
    size_t to_copy = (remaining < *out_len) ? remaining : *out_len;
    if (to_copy > 0) memcpy(out, zs->out + zs->out_pos, to_copy);
    zs->out_pos += to_copy;
    *out_len = to_copy;
    return 0;
}

/**
 * @brief Free a zstd state, its stream, and its buffers. Safe on NULL.
 * @param state zstd state allocated by zstd_init.
 */
static void zstd_cleanup(void *state) {
    cwist_zstd_state_t *zs = (cwist_zstd_state_t *)state;
    if (!zs) return;
    if (zs->cstream) ZSTD_freeCStream(zs->cstream);
    free(zs->accum);
    free(zs->out);
    free(zs);
}

static const cwist_compress_backend cwist_backend_zstd = {
    .encoding_name = "zstd",
    .init = zstd_init,
    .compress = zstd_compress,
    .finish = zstd_finish,
    .cleanup = zstd_cleanup,
};

/**
 * @brief Get the built-in zstd backend.
 * @return Pointer to the static zstd backend descriptor.
 */
const cwist_compress_backend *cwist_compress_backend_zstd(void) {
    return &cwist_backend_zstd;
}
/* --- Middleware helpers --- */

static int coding_equal(const char *a, const char *b, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        char ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return 0;
    }
    return 1;
}

static double parse_encoding_quality(const char *params, const char *end) {
    const char *p = params;
    while (p < end) {
        while (p < end && (*p == ';' || *p == ' ' || *p == '\t')) p++;
        const char *param_end = p;
        while (param_end < end && *param_end != ';') param_end++;
        const char *eq = memchr(p, '=', (size_t)(param_end - p));
        if (eq && eq - p == 1 && (p[0] == 'q' || p[0] == 'Q')) {
            const char *value = eq + 1;
            while (value < param_end && (*value == ' ' || *value == '\t')) value++;
            while (param_end > value && (param_end[-1] == ' ' || param_end[-1] == '\t'))
                param_end--;
            char buf[16];
            size_t len = (size_t)(param_end - value);
            if (len == 0 || len >= sizeof(buf)) return 0.0;
            memcpy(buf, value, len);
            buf[len] = '\0';
            char *parsed = NULL;
            double quality = strtod(buf, &parsed);
            return parsed != buf && parsed && *parsed == '\0' && quality >= 0.0 && quality <= 1.0
                       ? quality
                       : 0.0;
        }
        p = param_end;
    }
    return 1.0;
}

static double encoding_quality(const char *accept, const char *coding) {
    size_t coding_len = strlen(coding);
    double wildcard_quality = -1.0;
    const char *p = accept;
    while (*p) {
        const char *end = strchr(p, ',');
        if (!end) end = p + strlen(p);
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        const char *token_end = p;
        while (token_end < end && *token_end != ';' && *token_end != ' ' && *token_end != '\t')
            token_end++;
        size_t token_len = (size_t)(token_end - p);
        if (token_len == coding_len && coding_equal(p, coding, coding_len))
            return parse_encoding_quality(token_end, end);
        if (token_len == 1 && *p == '*' && wildcard_quality < 0.0)
            wildcard_quality = parse_encoding_quality(token_end, end);
        p = *end ? end + 1 : end;
    }
    return wildcard_quality > 0.0 ? wildcard_quality : 0.0;
}

/** Select the acceptable backend with the highest quality, preserving registration order on ties.
 */
static const cwist_compress_backend *select_backend(const char *accept_encoding) {
    if (!accept_encoding) return NULL;
    const cwist_compress_backend *snapshot[CWIST_MAX_BACKENDS];
    int count = 0;
    pthread_mutex_lock(&g_compress_lock);
    count = g_backend_count;
    for (int i = 0; i < count; ++i) {
        snapshot[i] = g_backends[i];
    }
    pthread_mutex_unlock(&g_compress_lock);

    const cwist_compress_backend *best = NULL;
    double best_quality = 0.0;
    for (int i = 0; i < count; ++i) {
        double quality = encoding_quality(accept_encoding, snapshot[i]->encoding_name);
        if (quality > best_quality) {
            best = snapshot[i];
            best_quality = quality;
        }
    }
    return best;
}

/**
 * @brief Remove all response headers matching @p key (case-insensitive).
 *
 * Frees the header's key and value strings, and frees the node itself unless
 * it is arena-owned.
 *
 * @param in,out head Pointer to the header list head; updated in place.
 * @param key Header name to remove.
 */
static void remove_header(cwist_http_header_node **head, const char *key) {
    cwist_http_header_node **curr = head;
    while (*curr) {
        if ((*curr)->key && (*curr)->key->data && strcasecmp((*curr)->key->data, key) == 0) {
            cwist_http_header_node *to_free = *curr;
            *curr = (*curr)->next;
            cwist_sstring_destroy(to_free->key);
            cwist_sstring_destroy(to_free->value);
            if (!to_free->arena_owned) {
                cwist_free(to_free);
            }
            continue;
        }
        curr = &(*curr)->next;
    }
}

static void weaken_strong_etag(cwist_http_header_node *headers) {
    for (cwist_http_header_node *node = headers; node; node = node->next) {
        if (!node->key || !node->key->data || !node->value || !node->value->data ||
            strcasecmp(node->key->data, "ETag") != 0)
            continue;
        const char *etag = node->value->data;
        if (!etag || strncmp(etag, "W/", 2) == 0) continue;
        size_t len = strlen(etag);
        char *weak = (char *)cwist_alloc(len + 3);
        if (!weak) continue;
        memcpy(weak, "W/", 2);
        memcpy(weak + 2, etag, len + 1);
        cwist_sstring_assign(node->value, weak);
        cwist_free(weak);
    }
}

static bool vary_has_accept_encoding(const cwist_http_header_node *headers) {
    for (const cwist_http_header_node *node = headers; node; node = node->next) {
        if (!node->key || !node->key->data || !node->value || !node->value->data ||
            strcasecmp(node->key->data, "Vary") != 0)
            continue;
        const char *p = node->value->data;
        while (*p) {
            while (*p == ' ' || *p == '\t' || *p == ',') p++;
            const char *end = p;
            while (*end && *end != ',') end++;
            const char *trim = end;
            while (trim > p && (trim[-1] == ' ' || trim[-1] == '\t')) trim--;
            if ((trim - p == 1 && *p == '*') ||
                (trim - p == 15 && strncasecmp(p, "Accept-Encoding", 15) == 0))
                return true;
            p = *end ? end + 1 : end;
        }
    }
    return false;
}

/* True for media types whose bytes are already compressed (#1581):
 * images other than SVG, audio, video, fonts in compressed containers and
 * archives. Running them through a compressor costs CPU and saves nothing. */
static bool content_type_is_precompressed(const char *ct) {
    if (!ct) return false;
    while (*ct == ' ' || *ct == '\t') ct++;
    size_t len = strcspn(ct, "; \t");
    if (len >= 6 && strncasecmp(ct, "image/", 6) == 0)
        return !(len == 13 && strncasecmp(ct, "image/svg+xml", 13) == 0) &&
               !(len == 12 && strncasecmp(ct, "image/x-icon", 12) == 0) &&
               !(len == 9 && strncasecmp(ct, "image/bmp", 9) == 0);
    if ((len >= 6 && strncasecmp(ct, "audio/", 6) == 0) ||
        (len >= 6 && strncasecmp(ct, "video/", 6) == 0))
        return true;
    static const char *const types[] = {
        "font/woff", "font/woff2", "application/zip", "application/gzip",
        "application/x-gzip", "application/zstd", "application/x-bzip2", "application/x-xz",
        "application/x-7z-compressed", "application/x-rar-compressed", "application/vnd.rar",
    };
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
        if (strlen(types[i]) == len && strncasecmp(ct, types[i], len) == 0) return true;
    }
    return false;
}

static void add_vary_accept_encoding(cwist_http_response *res) {
    if (vary_has_accept_encoding(res->headers)) return;
    cwist_error_t err = cwist_http_header_add(&res->headers, "Vary", "Accept-Encoding");
    cwist_error_dispose(&err);
}

/* --- One-shot body compression for the built-in backends (#1581) ---
 *
 * The generic backend interface makes the middleware hold the body, an
 * output buffer of body size + 256, and, for brotli and zstd, a merged
 * input copy plus a worst-case encoded buffer inside the backend: three to
 * four body-sized buffers at once. The built-in backends are driven through
 * their streaming encoders instead, straight from the response body into
 * one output buffer that starts at a quarter of the body and grows only as
 * far as the output needs. Output that would not end up smaller than the
 * body is abandoned as soon as it reaches the body size.
 */
typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    size_t limit; /* output must stay below this (the body size) */
} compress_out_t;

/** Make room for more output. Returns 0, or -1 when the output reached the
 * limit (not worth sending compressed) or memory ran out. */
static int compress_out_grow(compress_out_t *o) {
    if (o->cap >= o->limit) return -1;
    size_t new_cap = o->cap ? (o->cap > SIZE_MAX / 2 ? o->limit : o->cap * 2) : 4096;
    if (new_cap > o->limit) new_cap = o->limit;
    char *nb = (char *)cwist_realloc(o->buf, new_cap);
    if (!nb) return -1;
    o->buf = nb;
    o->cap = new_cap;
    return 0;
}

typedef struct {
    z_stream zs;
    bool ready;
} zlib_tls_slot_t;

typedef struct {
    zlib_tls_slot_t slots[2]; /* 0: gzip (15 + 16), 1: deflate (15) */
    bool key_registered;
    bool exiting;
} zlib_tls_cache_t;

static _Thread_local zlib_tls_cache_t t_zlib_tls;
static pthread_key_t g_zlib_tls_key;
static pthread_once_t g_zlib_tls_once = PTHREAD_ONCE_INIT;
static bool g_zlib_tls_key_ready = false;

static void zlib_tls_destroy(void *ptr) {
    zlib_tls_cache_t *cache = (zlib_tls_cache_t *)ptr;
    if (!cache) return;
    cache->exiting = true;
    for (int i = 0; i < 2; i++) {
        if (cache->slots[i].ready) {
            deflateEnd(&cache->slots[i].zs);
            memset(&cache->slots[i].zs, 0, sizeof(cache->slots[i].zs));
            cache->slots[i].ready = false;
        }
    }
    cache->key_registered = false;
}

static void zlib_tls_key_init(void) {
    if (pthread_key_create(&g_zlib_tls_key, zlib_tls_destroy) == 0) {
        g_zlib_tls_key_ready = true;
    }
}

static int zlib_run_stream(z_stream *zs, const char *in, size_t in_len, compress_out_t *o) {
    size_t in_off = 0;
    int rc = Z_OK;
    for (;;) {
        if (zs->avail_in == 0 && in_off < in_len) {
            size_t take = in_len - in_off;
            if (take > (size_t)(UINT_MAX / 2)) take = (size_t)(UINT_MAX / 2);
            zs->next_in = (Bytef *)(in + in_off);
            zs->avail_in = (uInt)take;
            in_off += take;
        }
        if (o->len == o->cap && compress_out_grow(o) != 0) break;
        size_t room = o->cap - o->len;
        if (room > (size_t)(UINT_MAX / 2)) room = (size_t)(UINT_MAX / 2);
        zs->next_out = (Bytef *)(o->buf + o->len);
        zs->avail_out = (uInt)room;
        rc = deflate(zs, in_off == in_len ? Z_FINISH : Z_NO_FLUSH);
        o->len += room - zs->avail_out;
        if (rc == Z_STREAM_END || (rc != Z_OK && rc != Z_BUF_ERROR)) break;
    }
    return rc;
}

static int compress_body_zlib_opts(int window_bits, int level, int strategy, const char *in,
                                   size_t in_len, compress_out_t *o) {
    int slot_idx = -1;
    if (level == Z_DEFAULT_COMPRESSION && strategy == Z_DEFAULT_STRATEGY) {
        if (window_bits == 15 + 16)
            slot_idx = 0;
        else if (window_bits == 15)
            slot_idx = 1;
    }

    if (slot_idx >= 0 && !t_zlib_tls.exiting) {
        if (pthread_once(&g_zlib_tls_once, zlib_tls_key_init) == 0 && g_zlib_tls_key_ready) {
            if (!t_zlib_tls.key_registered) {
                if (pthread_setspecific(g_zlib_tls_key, &t_zlib_tls) == 0) {
                    t_zlib_tls.key_registered = true;
                }
            }
            if (t_zlib_tls.key_registered) {
                zlib_tls_slot_t *slot = &t_zlib_tls.slots[slot_idx];
                if (slot->ready) {
                    if (deflateReset(&slot->zs) != Z_OK) {
                        deflateEnd(&slot->zs);
                        memset(&slot->zs, 0, sizeof(slot->zs));
                        slot->ready = false;
                    }
                }
                if (!slot->ready) {
                    memset(&slot->zs, 0, sizeof(slot->zs));
                    if (deflateInit2(&slot->zs, level, Z_DEFLATED, window_bits, 8, strategy) ==
                        Z_OK) {
                        slot->ready = true;
                    }
                }
                if (slot->ready) {
                    int rc = zlib_run_stream(&slot->zs, in, in_len, o);
                    slot->zs.next_in = NULL;
                    slot->zs.avail_in = 0;
                    slot->zs.next_out = NULL;
                    slot->zs.avail_out = 0;
                    if (rc != Z_STREAM_END && rc != Z_OK && rc != Z_BUF_ERROR) {
                        deflateEnd(&slot->zs);
                        memset(&slot->zs, 0, sizeof(slot->zs));
                        slot->ready = false;
                    }
                    return rc == Z_STREAM_END ? 0 : -1;
                }
            }
        }
    }

    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (deflateInit2(&zs, level, Z_DEFLATED, window_bits, 8, strategy) != Z_OK) return -1;
    int rc = zlib_run_stream(&zs, in, in_len, o);
    deflateEnd(&zs);
    return rc == Z_STREAM_END ? 0 : -1;
}

static int compress_body_zlib(int window_bits, const char *in, size_t in_len,
                              compress_out_t *o) {
    return compress_body_zlib_opts(window_bits, Z_DEFAULT_COMPRESSION, Z_DEFAULT_STRATEGY, in,
                                   in_len, o);
}

static int compress_body_brotli(const char *in, size_t in_len, compress_out_t *o) {
    BrotliEncoderState *enc = BrotliEncoderCreateInstance(NULL, NULL, NULL);
    if (!enc) return -1;
    BrotliEncoderSetParameter(enc, BROTLI_PARAM_QUALITY, (uint32_t)brotli_quality());
    BrotliEncoderSetParameter(enc, BROTLI_PARAM_LGWIN, BROTLI_DEFAULT_WINDOW);
    /* Lets the encoder size its ring buffer to the body, not the window. */
    BrotliEncoderSetParameter(enc, BROTLI_PARAM_SIZE_HINT,
                              in_len > (1u << 30) ? (1u << 30) : (uint32_t)in_len);
    size_t avail_in = in_len;
    const uint8_t *next_in = (const uint8_t *)in;
    int ok = -1;
    for (;;) {
        if (o->len == o->cap && compress_out_grow(o) != 0) break;
        size_t avail_out = o->cap - o->len;
        uint8_t *next_out = (uint8_t *)o->buf + o->len;
        size_t before = avail_out;
        if (!BrotliEncoderCompressStream(enc, BROTLI_OPERATION_FINISH, &avail_in, &next_in,
                                         &avail_out, &next_out, NULL))
            break;
        o->len += before - avail_out;
        if (BrotliEncoderIsFinished(enc)) {
            ok = 0;
            break;
        }
    }
    BrotliEncoderDestroyInstance(enc);
    return ok;
}

static int compress_body_zstd(const char *in, size_t in_len, compress_out_t *o) {
    ZSTD_CCtx *cctx = ZSTD_createCCtx();
    if (!cctx) return -1;
    int ok = -1;
    if (ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, ZSTD_CLEVEL_DEFAULT)) ||
        ZSTD_isError(ZSTD_CCtx_setPledgedSrcSize(cctx, (unsigned long long)in_len))) {
        ZSTD_freeCCtx(cctx);
        return -1;
    }
    ZSTD_inBuffer ib = {in, in_len, 0};
    for (;;) {
        if (o->len == o->cap && compress_out_grow(o) != 0) break;
        ZSTD_outBuffer ob = {o->buf + o->len, o->cap - o->len, 0};
        size_t rc = ZSTD_compressStream2(cctx, &ob, &ib, ZSTD_e_end);
        o->len += ob.pos;
        if (ZSTD_isError(rc)) break;
        if (rc == 0) {
            ok = 0;
            break;
        }
    }
    ZSTD_freeCCtx(cctx);
    return ok;
}

/**
 * @brief Compress @p in_len bytes with a built-in backend into @p o.
 * @return 1 when @p backend is built in and @p o holds a complete stream
 *         smaller than the input, 0 when it is built in but compression
 *         failed or did not pay off, -1 when @p backend is not built in.
 */
static int compress_body_builtin(const cwist_compress_backend *backend, const char *in,
                                 size_t in_len, compress_out_t *o) {
    int rc;
    if (backend == &cwist_backend_gzip)
        rc = compress_body_zlib(15 + 16, in, in_len, o);
    else if (backend == &cwist_backend_deflate)
        rc = compress_body_zlib(15, in, in_len, o);
    else if (backend == &cwist_backend_brotli)
        rc = compress_body_brotli(in, in_len, o);
    else if (backend == &cwist_backend_zstd)
        rc = compress_body_zstd(in, in_len, o);
    else
        return -1;
    return rc == 0 && o->len > 0 && o->len < in_len ? 1 : 0;
}

/**
 * @brief Compression middleware handler.
 *
 * Runs the next handler, then compresses the response body if the client
 * accepts a registered encoding and the response is eligible: not deferred,
 * not empty, not a pointer/file-stream body, status in the 2xx range, and at
 * least g_compress_min_size bytes. On success the body is replaced by the
 * compressed data and Content-Encoding is set (Content-Length is removed).
 * On any compression failure the original body is left untouched.
 *
 * @param req Request (Accept-Encoding selects the backend).
 * @param res Response produced by @p next; modified in place on success.
 * @param next Next handler in the chain.
 */
static bool compress_apply_result(cwist_http_response *res, const char *encoding_name,
                                  const char *buf, size_t len) {
    bool created_body = false;
    if (!res->body) {
        res->body = cwist_sstring_create();
        if (!res->body) return false;
        created_body = true;
    }
    cwist_error_t hdr_err = cwist_http_header_add(&res->headers, "Content-Encoding", encoding_name);
    if (!cwist_error_is_ok(&hdr_err)) {
        cwist_error_dispose(&hdr_err);
        if (created_body) {
            cwist_sstring_destroy(res->body);
            res->body = NULL;
        }
        return false;
    }
    cwist_error_dispose(&hdr_err);

    cwist_error_t body_err = cwist_sstring_assign_len(res->body, buf, len);
    if (!cwist_error_is_ok(&body_err)) {
        cwist_error_dispose(&body_err);
        remove_header(&res->headers, "Content-Encoding");
        if (created_body) {
            cwist_sstring_destroy(res->body);
            res->body = NULL;
        }
        return false;
    }
    cwist_error_dispose(&body_err);

    if (res->is_ptr_body) {
        if (res->ptr_body_cleanup && res->ptr_body) {
            res->ptr_body_cleanup(res->ptr_body, res->ptr_body_len, res->ptr_body_cleanup_ctx);
        }
        res->is_ptr_body = false;
        res->ptr_body = NULL;
        res->ptr_body_len = 0;
        res->ptr_body_cleanup = NULL;
        res->ptr_body_cleanup_ctx = NULL;
    }
    weaken_strong_etag(res->headers);
    remove_header(&res->headers, "Content-Length");
    return true;
}

static void cwist_mw_compress_handler_core(cwist_http_request *req, cwist_http_response *res,
                                           cwist_handler_func next, size_t min_body_size) {
    const char *accept = cwist_http_header_get(req->headers, "Accept-Encoding");
    const cwist_compress_backend *backend = select_backend(accept);

    next(req, res);

    /* A deferred response belongs to its cwist_async completion, which may
     * be writing it on another thread right now (cwist_async_respond(), the
     * timeout job); leave it alone. */
    if (cwist_async_res_deferred(res)) return;
    if (res->use_file_stream || res->stream_mode) return;
    if (res->status_code == CWIST_HTTP_PARTIAL_CONTENT ||
        cwist_http_header_get(req->headers, "Range") ||
        cwist_http_header_get(res->headers, "Content-Encoding") ||
        content_type_is_precompressed(cwist_http_header_get(res->headers, "Content-Type")))
        return;

    const char *src_data = NULL;
    size_t src_len = 0;
    if (res->is_ptr_body) {
        src_data = (const char *)res->ptr_body;
        src_len = res->ptr_body_len;
    } else if (res->body) {
        src_data = res->body->data;
        src_len = res->body->size;
    }

    if (src_data && src_len > 0 && src_len >= min_body_size && res->status_code >= 200 &&
        res->status_code < 300)
        add_vary_accept_encoding(res);
    if (!backend) return;
    if (!src_data || src_len == 0) return;
    if (res->status_code < 200 || res->status_code >= 300) return;
    if (src_len < min_body_size) return;

    compress_out_t bout = {.limit = src_len};
    bout.cap = src_len / 4 + 4096;
    if (bout.cap > bout.limit) bout.cap = bout.limit;
    bout.buf = (char *)cwist_malloc(bout.cap);
    if (!bout.buf) return;
    int builtin = compress_body_builtin(backend, src_data, src_len, &bout);
    if (builtin >= 0) {
        if (builtin == 1) {
            (void)compress_apply_result(res, backend->encoding_name, bout.buf, bout.len);
        }
        cwist_free(bout.buf);
        return;
    }
    cwist_free(bout.buf);

    void *state = NULL;
    if (backend->init(&state) != 0) return;

    if (src_len > SIZE_MAX - 256) {
        backend->cleanup(state);
        return;
    }
    size_t out_cap = src_len + 256;
    char *out_buf = (char *)cwist_malloc(out_cap);
    if (!out_buf) {
        backend->cleanup(state);
        return;
    }

    size_t total_out = 0;
    int ok = 1;

    /* Stream the entire body through the compressor */
    size_t in_offset = 0;
    while (in_offset < src_len && ok) {
        size_t chunk_in = src_len - in_offset;
        size_t chunk_out = out_cap - total_out;
        if (chunk_out == 0) {
            /* Grow output buffer */
            if (out_cap > SIZE_MAX / 2) {
                ok = 0;
                break;
            }
            size_t new_cap = out_cap * 2;
            char *new_buf = (char *)cwist_realloc(out_buf, new_cap);
            if (!new_buf) {
                ok = 0;
                break;
            }
            out_buf = new_buf;
            out_cap = new_cap;
            chunk_out = out_cap - total_out;
        }
        int flush = (in_offset + chunk_in >= src_len) ? 1 : 0;
        size_t written = chunk_out;
        if (backend->compress(state, src_data + in_offset, chunk_in, out_buf + total_out,
                              &written, flush) != 0) {
            ok = 0;
            break;
        }
        total_out += written;
        in_offset += chunk_in;
    }

    if (ok) {
        /* Drain trailing bytes, growing the buffer until the backend is
         * exhausted (brotli/zstd buffer the whole stream internally, so a
         * single fixed-size tail can truncate the output). */
        for (;;) {
            size_t tail = out_cap - total_out;
            if (tail == 0) {
                if (out_cap > SIZE_MAX / 2) {
                    ok = 0;
                    break;
                }
                size_t new_cap = out_cap * 2;
                char *new_buf = (char *)cwist_realloc(out_buf, new_cap);
                if (!new_buf) {
                    ok = 0;
                    break;
                }
                out_buf = new_buf;
                out_cap = new_cap;
                continue;
            }
            size_t wrote = tail;
            if (backend->finish(state, out_buf + total_out, &wrote) != 0) {
                ok = 0;
                break;
            }
            total_out += wrote;
            if (wrote < tail) break; /* drained */
        }
    }

    backend->cleanup(state);

    if (ok && total_out > 0 && total_out < src_len) {
        (void)compress_apply_result(res, backend->encoding_name, out_buf, total_out);
    }
    cwist_free(out_buf);
}

static size_t s_compress_min_sizes[CWIST_COMPRESS_MAX_CFGS];
static int s_compress_cfg_count = 0;

#define CWIST_COMPRESS_DEFINE_WRAPPER(N)                                                      \
    static void cwist_mw_compress_wrap_##N(cwist_http_request *req, cwist_http_response *res, \
                                           cwist_handler_func next) {                         \
        cwist_mw_compress_handler_core(req, res, next, s_compress_min_sizes[N]);              \
    }
CWIST_COMPRESS_DEFINE_WRAPPER(0)
CWIST_COMPRESS_DEFINE_WRAPPER(1)
CWIST_COMPRESS_DEFINE_WRAPPER(2)
CWIST_COMPRESS_DEFINE_WRAPPER(3)
CWIST_COMPRESS_DEFINE_WRAPPER(4)
CWIST_COMPRESS_DEFINE_WRAPPER(5)
CWIST_COMPRESS_DEFINE_WRAPPER(6)
CWIST_COMPRESS_DEFINE_WRAPPER(7)
CWIST_COMPRESS_DEFINE_WRAPPER(8)
CWIST_COMPRESS_DEFINE_WRAPPER(9)
CWIST_COMPRESS_DEFINE_WRAPPER(10)
CWIST_COMPRESS_DEFINE_WRAPPER(11)
CWIST_COMPRESS_DEFINE_WRAPPER(12)
CWIST_COMPRESS_DEFINE_WRAPPER(13)
CWIST_COMPRESS_DEFINE_WRAPPER(14)
CWIST_COMPRESS_DEFINE_WRAPPER(15)

static cwist_middleware_func s_compress_wrappers[CWIST_COMPRESS_MAX_CFGS] = {
    cwist_mw_compress_wrap_0,  cwist_mw_compress_wrap_1,  cwist_mw_compress_wrap_2,
    cwist_mw_compress_wrap_3,  cwist_mw_compress_wrap_4,  cwist_mw_compress_wrap_5,
    cwist_mw_compress_wrap_6,  cwist_mw_compress_wrap_7,  cwist_mw_compress_wrap_8,
    cwist_mw_compress_wrap_9,  cwist_mw_compress_wrap_10, cwist_mw_compress_wrap_11,
    cwist_mw_compress_wrap_12, cwist_mw_compress_wrap_13, cwist_mw_compress_wrap_14,
    cwist_mw_compress_wrap_15,
};

static void cwist_mw_compress_handler(cwist_http_request *req, cwist_http_response *res,
                                      cwist_handler_func next) {
    size_t min_size = atomic_load_explicit(&g_compress_min_size, memory_order_acquire);
    cwist_mw_compress_handler_core(req, res, next, min_size);
}

static void cwist_mw_compress_handler_ex(cwist_http_request *req, cwist_http_response *res,
                                         cwist_handler_func next, void *user_ctx) {
    const cwist_compress_config_t *cfg = user_ctx;
    cwist_mw_compress_handler_core(req, res, next, cfg ? cfg->min_body_size : 0);
}

/**
 * @brief Create the response compression middleware.
 * @param min_body_size Minimum body size, in bytes, for compression to apply.
 * @return Middleware handler that compresses eligible responses.
 */
/* #1679: a middleware created while no backend is registered used to
 * compress nothing (while still adding Vary). It now registers the built-in
 * backends, preferred in this order on equal quality. Called at setup time,
 * like cwist_compress_register_backend(). */
static void register_default_backends(void) {
    pthread_mutex_lock(&g_compress_lock);
    if (g_backend_count == 0) {
        const cwist_compress_backend *defaults[4] = {
            cwist_compress_backend_brotli(),
            cwist_compress_backend_zstd(),
            cwist_compress_backend_gzip(),
            cwist_compress_backend_deflate(),
        };
        for (size_t i = 0; i < 4 && g_backend_count < CWIST_MAX_BACKENDS; ++i) {
            if (defaults[i]) g_backends[g_backend_count++] = defaults[i];
        }
    }
    pthread_mutex_unlock(&g_compress_lock);
}

cwist_middleware_func cwist_mw_compress(size_t min_body_size) {
    register_default_backends();
    pthread_mutex_lock(&g_compress_lock);
    for (int i = 0; i < s_compress_cfg_count; ++i) {
        if (s_compress_min_sizes[i] == min_body_size) {
            cwist_middleware_func existing = s_compress_wrappers[i];
            pthread_mutex_unlock(&g_compress_lock);
            return existing;
        }
    }
    if (s_compress_cfg_count < CWIST_COMPRESS_MAX_CFGS) {
        int slot = s_compress_cfg_count++;
        s_compress_min_sizes[slot] = min_body_size;
        cwist_middleware_func mw = s_compress_wrappers[slot];
        pthread_mutex_unlock(&g_compress_lock);
        return mw;
    }
    pthread_mutex_unlock(&g_compress_lock);
    atomic_store_explicit(&g_compress_min_size, min_body_size, memory_order_release);
    return cwist_mw_compress_handler;
}

/** Create compression middleware with an independent threshold per registration. */
cwist_middleware_func_ex cwist_mw_compress_ex(size_t min_body_size, void **user_ctx,
                                              cwist_middleware_ctx_destroy_func *destroy) {
    if (!user_ctx || !destroy) return NULL;
    register_default_backends();
    cwist_compress_config_t *cfg = cwist_alloc(sizeof(*cfg));
    if (!cfg) return NULL;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(cfg);
    cfg->min_body_size = min_body_size;
    *user_ctx = cfg;
    *destroy = cwist_free;
    return cwist_mw_compress_handler_ex;
}
