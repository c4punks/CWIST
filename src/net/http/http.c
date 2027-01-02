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
#include "http_internal.h"
#include <cwist/net/http/http.h>
#include <cwist/net/http/https.h>
#include <cwist/core/mem/gc.h>
#include <cwist/sys/wasi.h>
#include <cwist/net/http/session.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/sys/err/cwist_err.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/arena.h>
#include <cwist/sys/app/shutdown.h>
#include <cwist/sys/io/reactor.h>
#include "../../sys/io/reactor_rx.h"
#include "../../sys/io/async_debug.h"
#include <cwist/net/http/writer_fast.h>
#include <cwist/core/log.h>
#include <cwist/sys/metrics/metrics.h>
#include <ttak/mols_control.h>
#include <ttak/net/lattice.h>
#include <ttak/priority/scheduler.h>
#include "simd_parser.h"
#include "async_internal.h"
#include "http_header_internal.h"
#include "cond_clock.h"
#include "http_live.h"
#include "sockopts.h"
#ifdef CWIST_HTTP3
#include "http3_global.h"
#endif

#include <limits.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <strings.h>
#include <errno.h>
#include <cwist/sys/platform.h>
#if defined(CWIST_PLATFORM_HOSTED) && !defined(CWIST_PLATFORM_NO_PROC)
#include <sys/mman.h>
#endif
#include "http_date_internal.h"
#ifndef CWIST_BAREMETAL /* newlib ships no poll/socket/inet headers */
#include <poll.h>
#endif
#ifndef CWIST_PLATFORM_NO_PROC
#include <signal.h>
#endif
#include <time.h>
#ifdef CWIST_BAREMETAL
time_t timegm(struct tm *tm); /* newlib has none: src/sys/port/baremetal.c */
#endif

#include <sys/types.h>
#include <unistd.h>
#if defined(CWIST_PLATFORM_HOSTED)
#include <sys/wait.h>
#endif
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#ifndef CWIST_BAREMETAL
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#endif
#include <sys/stat.h>
#ifndef CWIST_PLATFORM_NO_PROC
#include <sys/resource.h>
#endif
#include <fcntl.h>
#ifdef __linux__
#include <sys/epoll.h>
#endif
#if defined(__linux__)
#include <sys/sendfile.h>
#endif
#if defined(__APPLE__) || defined(__FreeBSD__)
#include <sys/uio.h>
#endif
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
#include <sys/event.h>
#endif

static __thread const cwist_http_async_conn_t *t_broken_coalesce_conn = NULL;

void cwist_http_coalesce_clear_broken(const cwist_http_async_conn_t *conn) {
    if (!conn || t_broken_coalesce_conn == conn) {
        t_broken_coalesce_conn = NULL;
    }
}

bool cwist_http_coalesce_take_broken(const cwist_http_async_conn_t *conn) {
    if (conn && t_broken_coalesce_conn == conn) {
        t_broken_coalesce_conn = NULL;
        return true;
    }
    return false;
}

/**
 * @file http.c
 * @brief Core HTTP request/response allocation, serialization, socket, and server-loop helpers.
 */

const int CWIST_CREATE_SOCKET_FAILED = -1;
const int CWIST_HTTP_UNAVAILABLE_ADDRESS = -2;
const int CWIST_HTTP_BIND_FAILED = -3;
const int CWIST_HTTP_SETSOCKOPT_FAILED = -4;
const int CWIST_HTTP_LISTEN_FAILED = -5;

/* --- Helpers --- */

/**
 * @brief Convert a HTTP method enum into its wire-format token.
 * @param method HTTP method enum value.
 * @return Static string name for the method.
 */
const char *cwist_http_method_to_string(cwist_http_method_t method) {
    switch (method) {
        case CWIST_HTTP_GET: return "GET";
        case CWIST_HTTP_POST: return "POST";
        case CWIST_HTTP_PUT: return "PUT";
        case CWIST_HTTP_DELETE: return "DELETE";
        case CWIST_HTTP_PATCH: return "PATCH";
        case CWIST_HTTP_HEAD: return "HEAD";
        case CWIST_HTTP_OPTIONS: return "OPTIONS";
        case CWIST_HTTP_CONNECT: return "CONNECT";
        default: return "UNKNOWN";
    }
}

#define MAKE_MAGIC4(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

#define MAGIC_POST MAKE_MAGIC4('P', 'O', 'S', 'T')
#define MAGIC_DELE MAKE_MAGIC4('D', 'E', 'L', 'E')
#define MAGIC_HEAD MAKE_MAGIC4('H', 'E', 'A', 'D')

/**
 * @brief Parse a method token (with explicit length) into a method enum.
 *
 * Uses a SWAR 4-byte magic fast path for GET/POST/PUT/DELETE/HEAD, then
 * exact-length comparisons.
 * @return Matching method, or CWIST_HTTP_UNKNOWN.
 */
cwist_http_method_t cwist_http_string_to_method_len(const char *str, size_t len) {
    if (!str || len == 0) return CWIST_HTTP_UNKNOWN;

    /* Fast path: 4-byte magic lookup for POST, DELETE and HEAD.  The length
     * test keeps the match exact; GET and PUT are three bytes long and are
     * handled below. */
    if (len >= 4) {
        uint32_t m = 0;
        memcpy(&m, str, sizeof(uint32_t));
        switch (m) {
            case MAGIC_POST:
                if (len == 4) return CWIST_HTTP_POST;
                break;
            case MAGIC_DELE:
                if (len == 6 && str[4] == 'T' && str[5] == 'E') return CWIST_HTTP_DELETE;
                break;
            case MAGIC_HEAD:
                if (len == 4) return CWIST_HTTP_HEAD;
                break;
            default: break;
        }
    }

    if (len == 3) {
        uint32_t v = 0;
        memcpy(&v, str, 3);
        if ((v & 0x00FFFFFF) == 0x00544547) return CWIST_HTTP_GET;
        if ((v & 0x00FFFFFF) == 0x00545550) return CWIST_HTTP_PUT;
    } else if (len == 4) {
        uint32_t v = 0;
        memcpy(&v, str, 4);
        if (v == 0x54534F50) return CWIST_HTTP_POST;
        if (v == 0x44414548) return CWIST_HTTP_HEAD;
    } else if (len == 5) {
        if (memcmp(str, "PATCH", 5) == 0) return CWIST_HTTP_PATCH;
    } else if (len == 6) {
        if (memcmp(str, "DELETE", 6) == 0) return CWIST_HTTP_DELETE;
    } else if (len == 7) {
        if (memcmp(str, "OPTIONS", 7) == 0) return CWIST_HTTP_OPTIONS;
        if (memcmp(str, "CONNECT", 7) == 0) return CWIST_HTTP_CONNECT;
    }
    return CWIST_HTTP_UNKNOWN;
}

/**
 * @brief Parse a NUL-terminated method string into a method enum.
 * @return Matching method, or CWIST_HTTP_UNKNOWN for NULL/unrecognized input.
 */
cwist_http_method_t cwist_http_string_to_method(const char *method_str) {
    if (!method_str) return CWIST_HTTP_UNKNOWN;
    return cwist_http_string_to_method_len(method_str, strlen(method_str));
}

/* --- Header Manipulation --- */

/**
 * @brief Allocate a fixed-size struct from an arena, falling back to the heap.
 * @param arena Request/response arena, or NULL for plain heap allocation.
 * @param size Struct size in bytes.
 * @return Zeroed memory block, or NULL when both paths fail.
 */
static void *cwist_http_struct_alloc(cwist_arena_t *arena, size_t size) {
    void *p = arena ? cwist_arena_alloc(arena, size) : NULL;
    if (p) {
        memset(p, 0, size);
        return p;
    }
    return cwist_alloc(size);
}

/**
 * @brief Create an sstring whose struct lives in an arena when possible.
 *
 * The character buffer still comes from the heap (cwist_realloc); only the
 * fixed-size cwist_sstring struct is bump-allocated. Arena-owned structs get
 * owns_storage = false so cwist_sstring_destroy releases the buffer but
 * leaves the struct to the arena.
 */
static cwist_sstring *cwist_http_sstring_create(cwist_arena_t *arena) {
    bool from_arena = false;
    cwist_sstring *str = NULL;
    if (arena) {
        str = (cwist_sstring *)cwist_arena_alloc(arena, sizeof(cwist_sstring));
        if (str) from_arena = true;
    }
    if (!str) {
        str = (cwist_sstring *)cwist_alloc(sizeof(cwist_sstring));
    }
    if (!str) return NULL;

    memset(str, 0, sizeof(cwist_sstring));
    str->is_fixed = false;
    str->owns_storage = !from_arena;
    str->size = 0;
    str->data = NULL;
    str->get_size = cwist_sstring_get_size;
    str->compare = cwist_sstring_compare_sstring;
    str->copy = cwist_sstring_copy_sstring;
    str->append = cwist_sstring_append_sstring;

    return str;
}

/**
 * @brief Assign into an sstring, carving the character buffer from an arena.
 *
 * Arena-backed buffers are marked as borrowed so sstring teardown never
 * frees them individually (the arena releases everything in one shot) and a
 * later mutation transparently detaches to the heap. Falls back to a regular
 * heap assign when the arena is NULL or exhausted.
 */
cwist_error_t cwist_http_priv_sstring_assign_arena(cwist_sstring *str, cwist_arena_t *arena,
                                                     const char *data, size_t len) {
    if (arena) {
        if (len == SIZE_MAX) {
            cwist_error_t err = make_error(CWIST_ERR_INT8);
            err.error.err_i8 = ERR_SSTRING_OUTOFBOUND;
            return err;
        }
        char *buf = (char *)cwist_arena_alloc(arena, len + 1);
        if (buf) {
            if (str->data && !str->borrows_buffer) {
                cwist_free(str->base ? str->base : str->data);
            }
            if (data && len > 0) memcpy(buf, data, len);
            buf[len] = '\0';
            str->base = NULL;
            str->data = buf;
            str->size = len;
            str->capacity = 0; ///< arena capacity is unknown until detach
            str->borrows_buffer = true;
            cwist_error_t err = make_error(CWIST_ERR_INT8);
            err.error.err_i8 = ERR_SSTRING_OKAY;
            return err;
        }
    }
    return cwist_sstring_assign_len(str, data, len);
}

/**
 * @brief Prepend one header node with length, optionally bump-allocated from an arena.
 */
cwist_error_t cwist_http_priv_header_add_ex_len(cwist_http_header_node **head,
                                                  cwist_arena_t *arena, const char *key,
                                                  size_t key_len, const char *value,
                                                  size_t value_len) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);

    bool from_arena = false;
    cwist_http_header_node *node = NULL;
    if (arena) {
        node = (cwist_http_header_node *)cwist_arena_alloc(arena, sizeof(cwist_http_header_node));
        if (node) {
            memset(node, 0, sizeof(cwist_http_header_node));
            from_arena = true;
        }
    }
    if (!node) {
        node = (cwist_http_header_node *)cwist_alloc(sizeof(cwist_http_header_node));
    }
    if (!node) {
        err = make_error(CWIST_ERR_JSON);
        err.error.err_json = cJSON_CreateObject();
        cJSON_AddStringToObject(err.error.err_json, "http_error", "Failed to allocate header");
        return err;
    }
    node->arena_owned = from_arena;

    node->key = cwist_http_sstring_create(arena);
    node->value = cwist_http_sstring_create(arena);
    node->next = NULL;

    bool ok = node->key && node->value;
    if (ok) {
        cwist_error_t kerr = cwist_http_priv_sstring_assign_arena(node->key, arena, key, key_len);
        ok = cwist_error_is_ok(&kerr);
        cwist_error_dispose(&kerr);
    }
    if (ok) {
        cwist_error_t verr = cwist_http_priv_sstring_assign_arena(node->value, arena, value, value_len);
        ok = cwist_error_is_ok(&verr);
        cwist_error_dispose(&verr);
    }
    if (!ok) {
        /* A half-built node would serialize as an empty or missing header;
         * release it and report the failure instead. */
        cwist_http_header_free_all(node);
        err = make_error(CWIST_ERR_JSON);
        err.error.err_json = cJSON_CreateObject();
        cJSON_AddStringToObject(err.error.err_json, "http_error",
                                "Failed to allocate header strings");
        return err;
    }

    node->next = *head;
    *head = node;

    err.error.err_i16 = 0; // Success
    return err;
}

/**
 * @brief Prepend one header node, optionally bump-allocated from an arena.
 * @param head Header-list head pointer to update.
 * @param arena Arena to carve the node from, or NULL for heap allocation.
 * @param key Header name to store.
 * @param value Header value to store.
 * @return Tagged CWIST error describing success or allocation failure.
 */
static cwist_error_t cwist_http_header_add_ex(cwist_http_header_node **head, cwist_arena_t *arena,
                                              const char *key, const char *value) {
    return cwist_http_priv_header_add_ex_len(head, arena, key, key ? strlen(key) : 0, value,
                                        value ? strlen(value) : 0);
}

/**
 * @brief Prepend a header whose key/value live in static storage (zero-copy).
 *
 * Used for compile-time constant headers such as the default security set:
 * the node and sstring structs come from the arena and the character bytes
 * are borrowed, so a default response pays no heap traffic for headers at
 * all. Key and value must outlive the header list.
 */
static cwist_error_t cwist_http_header_add_static(cwist_http_header_node **head,
                                                  cwist_arena_t *arena, const char *key,
                                                  const char *value) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);

    bool from_arena = false;
    cwist_http_header_node *node = NULL;
    if (arena) {
        node = (cwist_http_header_node *)cwist_arena_alloc(arena, sizeof(cwist_http_header_node));
        if (node) {
            memset(node, 0, sizeof(cwist_http_header_node));
            from_arena = true;
        }
    }
    if (!node) {
        node = (cwist_http_header_node *)cwist_alloc(sizeof(cwist_http_header_node));
    }
    if (!node) {
        err = make_error(CWIST_ERR_JSON);
        err.error.err_json = cJSON_CreateObject();
        cJSON_AddStringToObject(err.error.err_json, "http_error", "Failed to allocate header");
        return err;
    }
    node->arena_owned = from_arena;

    node->key = cwist_http_sstring_create(arena);
    node->value = cwist_http_sstring_create(arena);
    node->next = NULL;

    if (!node->key || !node->value) {
        /* Heap-allocated string structs would otherwise leak here. */
        cwist_sstring_destroy(node->key);
        cwist_sstring_destroy(node->value);
        if (!from_arena) cwist_free(node);
        err = make_error(CWIST_ERR_JSON);
        err.error.err_json = cJSON_CreateObject();
        cJSON_AddStringToObject(err.error.err_json, "http_error",
                                "Failed to allocate header strings");
        return err;
    }

    cwist_sstring_borrow(node->key, key, strlen(key));
    cwist_sstring_borrow(node->value, value, strlen(value));

    node->next = *head;
    *head = node;

    err.error.err_i16 = 0; // Success
    return err;
}

/* RFC 9110 tchar LUT: A-Z, a-z, 0-9, !#$%&'*+-.^_`|~ */
const unsigned char cwist_http_priv_tchar_lut[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 1, 0, 1, 1, 1, 1, 1, 0, 0, 1, 1, 0, 1, 1, 0,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0,
    0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 0, 1, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
};

/* RFC 9110 field-value LUT: allow 0x09, 0x20..0x7E, 0x80..0xFF; reject 0x00..0x08, 0x0A..0x1F, 0x7F. */
const unsigned char cwist_http_priv_field_val_lut[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
};

static const char http_digit_pairs[200] =
    "0001020304050607080910111213141516171819"
    "2021222324252627282930313233343536373839"
    "4041424344454647484950515253545556575859"
    "6061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

static inline bool http_ascii_ieq_len(const char *a, const char *b, size_t len) {
    for (size_t i = 0; i < len; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if ((unsigned int)(ca - 'A') <= (unsigned int)('Z' - 'A')) ca |= 0x20u;
        if ((unsigned int)(cb - 'A') <= (unsigned int)('Z' - 'A')) cb |= 0x20u;
        if (ca != cb) return false;
    }
    return true;
}

static inline char *http_format_u64_dec(uint64_t v, char buf[20], size_t *out_len) {
    char *p = buf + 20;
    while (v >= 100u) {
        uint64_t idx = (v % 100u) * 2u;
        v /= 100u;
        p -= 2;
        p[0] = http_digit_pairs[idx];
        p[1] = http_digit_pairs[idx + 1];
    }
    if (v < 10u) {
        *--p = (char)('0' + v);
    } else {
        uint64_t idx = v * 2u;
        p -= 2;
        p[0] = http_digit_pairs[idx];
        p[1] = http_digit_pairs[idx + 1];
    }
    *out_len = (size_t)((buf + 20) - p);
    return p;
}

static inline size_t http_format_chunk_hdr(size_t len, char out[24]) {
    static const char hex[16] = "0123456789abcdef";
    char tmp[16];
    char *p = tmp + sizeof(tmp);
    do {
        *--p = hex[len & 0x0Fu];
        len >>= 4;
    } while (len != 0);
    size_t hlen = (size_t)((tmp + sizeof(tmp)) - p);
    memcpy(out, p, hlen);
    out[hlen] = '\r';
    out[hlen + 1] = '\n';
    return hlen + 2;
}

/** @brief True when @p name is a non-empty RFC 9110 field-name token (no ':', whitespace, or CTLs).
 */
static bool cwist_http_header_name_is_safe_len(const char *name, size_t len) {
    if (!name || len == 0) return false;
    for (size_t i = 0; i < len; i++) {
        if (!cwist_http_priv_tchar_lut[(unsigned char)name[i]]) return false;
    }
    return true;
}

static bool cwist_http_header_name_is_safe(const char *name) {
    return name && cwist_http_header_name_is_safe_len(name, strlen(name));
}

/** @brief True when a header value contains no CTL bytes (0x00..0x1f except HTAB, and 0x7f). */
static bool cwist_http_header_value_is_safe_len(const char *value, size_t len) {
    if (!value) return len == 0;
    for (size_t i = 0; i < len; i++) {
        if (!cwist_http_priv_field_val_lut[(unsigned char)value[i]]) return false;
    }
    return true;
}

static bool cwist_http_header_value_is_safe(const char *value) {
    if (!value) return true;
    return cwist_http_header_value_is_safe_len(value, strlen(value));
}

/** @brief True when an Alt-Svc value contains no ASCII control bytes except HTAB. */
static bool cwist_http_alt_svc_is_safe(const char *text) {
    return cwist_http_header_value_is_safe(text);
}

/**
 * @brief Prepend one header node to the linked-list header collection.
 * @param head Header-list head pointer to update.
 * @param key Header name to store.
 * @param value Header value to store.
 * @return Tagged CWIST error: INT16 0 on success, INT16 -1 when head is NULL,
 *         key is not a valid field-name token, or value contains control bytes
 *         other than HTAB (nothing is added), or a JSON error on allocation failure.
 */
cwist_error_t cwist_http_header_add(cwist_http_header_node **head, const char *key,
                                    const char *value) {
    /* Match serialize_headers() and cwist_http_response_header_add(): reject
     * invalid token names and CTL bytes (0x00..0x1f except HTAB, and 0x7f). */
    if (!head || !cwist_http_header_name_is_safe(key) || !cwist_http_header_value_is_safe(value)) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -1;
        return err;
    }
    return cwist_http_header_add_ex(head, NULL, key, value);
}

cwist_error_t cwist_http_header_add_pseudo(cwist_http_header_node **head, const char *key,
                                           const char *value) {
    if (!head || !key || key[0] != ':' || !cwist_http_header_name_is_safe(key + 1) ||
        !cwist_http_header_value_is_safe(value)) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -1;
        return err;
    }
    return cwist_http_header_add_ex(head, NULL, key, value);
}

cwist_error_t cwist_http_response_header_add_borrowed(cwist_http_response *res, const char *key,
                                                      const char *value) {
    if (!res || !key || !value || !cwist_http_header_name_is_safe(key) ||
        !cwist_http_header_value_is_safe(value)) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -1;
        return err;
    }
    return cwist_http_header_add_static(&res->headers, (cwist_arena_t *)res->arena, key, value);
}

cwist_error_t cwist_http_response_header_add(cwist_http_response *res, const char *key,
                                             const char *value) {
    if (!res || !cwist_http_header_name_is_safe(key) || !cwist_http_header_value_is_safe(value)) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -1;
        return err;
    }
    return cwist_http_header_add_ex(&res->headers, (cwist_arena_t *)res->arena, key, value);
}

/**
 * @brief Append a Cookie field value, joining multiple Cookie headers with "; ".
 * @param head Header-list head pointer to update.
 * @param value Cookie field value to append.
 * @return Tagged CWIST error: INT16 0 on success, or error without dropping
 *         existing cookie values on invalid input, overflow, or allocation failure.
 */
cwist_error_t cwist_http_header_add_cookie_field(cwist_http_header_node **head, const char *value) {
    if (!head || !value || !cwist_http_header_value_is_safe(value)) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -1;
        return err;
    }
    const char *existing = cwist_http_header_get(*head, "cookie");
    if (!existing) return cwist_http_header_add(head, "cookie", value);
    size_t a = strlen(existing), b = strlen(value);
    if (a > SIZE_MAX - 3 || b > SIZE_MAX - 3 - a) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -1;
        return err;
    }
    char *joined = cwist_alloc(a + 2 + b + 1);
    if (!joined) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -1;
        return err;
    }
    memcpy(joined, existing, a);
    memcpy(joined + a, "; ", 2);
    memcpy(joined + a + 2, value, b + 1);
    cwist_http_header_node *new_node = NULL;
    cwist_error_t err = cwist_http_header_add(&new_node, "cookie", joined);
    cwist_free(joined);
    if (!cwist_error_is_ok(&err) || !new_node) {
        if (cwist_error_is_ok(&err)) {
            err = make_error(CWIST_ERR_INT16);
            err.error.err_i16 = -1;
        }
        return err;
    }
    cwist_http_header_remove(head, "cookie");
    new_node->next = *head;
    *head = new_node;
    return err;
}

char *cwist_http_header_get(cwist_http_header_node *head, const char *key) {
    if (!head || !key) return NULL;
    size_t klen = strlen(key);
    cwist_http_header_node *curr = head;
    while (curr) {
        if (curr->key && curr->key->data && curr->key->size == klen) {
            if (http_ascii_ieq_len(curr->key->data, key, klen)) {
                return curr->value ? curr->value->data : NULL;
            }
        }
        curr = curr->next;
    }
    return NULL;
}

/**
 * @brief Unlink and release every header node matching a name.
 * @param head Pointer to the header-list head; updated as nodes are removed.
 * @param key Header name (case-insensitive) to remove; all duplicates go.
 * @return Number of nodes removed.
 *
 * Ownership is handled per node: heap-owned nodes are freed, arena-owned
 * nodes are left for the arena to reclaim, and borrowed key/value buffers
 * are never freed individually.  Applications should call this instead of
 * hand-rolling unlink loops, which have repeatedly gotten that bookkeeping
 * wrong.
 */
size_t cwist_http_header_remove(cwist_http_header_node **head, const char *key) {
    if (!head || !key) return 0;
    size_t removed = 0;
    while (*head) {
        cwist_http_header_node *node = *head;
        if (node->key && node->key->data && strcasecmp(node->key->data, key) == 0) {
            *head = node->next;
            cwist_sstring_destroy(node->key);
            cwist_sstring_destroy(node->value);
            if (!node->arena_owned) cwist_free(node);
            removed++;
        } else {
            head = &node->next;
        }
    }
    return removed;
}

/**
 * @brief Add default security headers to an HTTP response if not already present.
 *
 * Safe to call for both HTTP and HTTPS responses.  HSTS is intentionally
 * omitted here because RFC 6797 section 7.2 forbids sending it over plain HTTP;
 * browsers ignore it on non-TLS connections anyway.  Use
 * cwist_http_response_add_hsts() from your HTTPS handler to add it there.
 *
 * @param res Response object to populate.
 */
void cwist_http_response_add_security_headers(cwist_http_response *res) {
    if (!res) return;
    cwist_arena_t *arena = (cwist_arena_t *)res->arena;

    /* All key/value pairs are compile-time constants: borrow them instead of
     * heap-copying, so a default response performs zero heap allocations for
     * its security headers (arena carve only). */
    if (!cwist_http_header_get(res->headers, "X-Frame-Options")) {
        cwist_http_header_add_static(&res->headers, arena, "X-Frame-Options", "DENY");
    }
    if (!cwist_http_header_get(res->headers, "X-Content-Type-Options")) {
        cwist_http_header_add_static(&res->headers, arena, "X-Content-Type-Options", "nosniff");
    }
    if (!cwist_http_header_get(res->headers, "Referrer-Policy")) {
        cwist_http_header_add_static(&res->headers, arena, "Referrer-Policy",
                                     "strict-origin-when-cross-origin");
    }
    if (!cwist_http_header_get(res->headers, "Content-Security-Policy")) {
        cwist_http_header_add_static(
            &res->headers, arena, "Content-Security-Policy",
            "default-src 'self'; "
            "script-src 'self' https://cdnjs.cloudflare.com; "
            "style-src 'self' 'unsafe-inline' https://fonts.googleapis.com https://cdn.jsdelivr.net https://cdnjs.cloudflare.com; "
            "font-src 'self' https://fonts.gstatic.com https://cdn.jsdelivr.net; "
            "img-src 'self'; "
            "connect-src 'self'; "
            "frame-ancestors 'none'; "
            "base-uri 'self'; "
            "form-action 'self'; "
            "object-src 'none';");
    }
    if (!cwist_http_header_get(res->headers, "Cross-Origin-Resource-Policy")) {
        cwist_http_header_add_static(&res->headers, arena, "Cross-Origin-Resource-Policy",
                                     "same-origin");
    }
    /* Permissions-Policy (W3C Permissions Policy Level 2) — deny access to
     * sensitive browser APIs that CWIST apps almost never need.  Callers that
     * require a specific feature can set the header before calling this
     * function; the existing-header check below will skip the default. */
    if (!cwist_http_header_get(res->headers, "Permissions-Policy")) {
        cwist_http_header_add_static(&res->headers, arena, "Permissions-Policy",
                                     "camera=(), microphone=(), geolocation=(), payment=(), "
                                     "usb=(), interest-cohort=()");
    }
    if (!cwist_http_header_get(res->headers, "Cross-Origin-Opener-Policy")) {
        cwist_http_header_add_static(&res->headers, arena, "Cross-Origin-Opener-Policy",
                                     "same-origin");
    }
}

/**
 * @brief Add Strict-Transport-Security to a TLS response (HTTPS only).
 *
 * RFC 6797 section 7.2 prohibits HSTS over plain HTTP.  Call this only from an
 * HTTPS handler, after cwist_http_response_add_security_headers().
 * No-op when the header is already present.
 *
 * @param res Response object to populate.
 */
void cwist_http_response_add_hsts(cwist_http_response *res) {
    if (!res) return;
    cwist_arena_t *arena = (cwist_arena_t *)res->arena;
    if (!cwist_http_header_get(res->headers, "Strict-Transport-Security")) {
        cwist_http_header_add_static(&res->headers, arena, "Strict-Transport-Security",
                                     "max-age=31536000; includeSubDomains");
    }
}

/**
 * @brief Destroy every node in a request or response header list.
 * @param head Head of the header linked list.
 */
void cwist_http_header_free_all(cwist_http_header_node *head) {
    cwist_http_header_node *curr = head;
    while (curr) {
        cwist_http_header_node *next = curr->next;
        cwist_sstring_destroy(curr->key);
        cwist_sstring_destroy(curr->value);
        if (!curr->arena_owned) {
            cwist_free(curr);
        }
        curr = next;
    }
}

/**
 * @brief Copy the cached RFC 7231 IMF-fixdate string for the current second.
 * @param out_buf Destination buffer; receives 29 date bytes plus NUL.
 * @return false when the host has no wall clock (time() fails, e.g. a board
 *         without an RTC); the caller then omits Date, as RFC 9110 section
 *         6.6.1 requires of servers without a clock.
 * @note Each thread caches its own (second, string) pair, so the once-per-second
 *       recompute needs no lock: at a second boundary every worker recomputes
 *       its own copy once and concurrent one-time recomputes yield the same value.
 */
static const char *cwist_get_cached_date_ptr(void) {
    static _Thread_local time_t cached_sec = (time_t)-1;
    static _Thread_local char date_str[36];

    time_t now = time(NULL);
    if (now == (time_t)-1) return NULL;
    if (now != cached_sec) {
        struct tm gmt;
#if defined(_WIN32)
        gmtime_s(&gmt, &now);
#else
        gmtime_r(&now, &gmt);
#endif
        cwist_http_format_tm(&gmt, date_str, sizeof(date_str));
        cached_sec = now;
    }
    return date_str;
}

static inline bool cwist_copy_cached_date_header(char *dst) {
    const char *cached = cwist_get_cached_date_ptr();
    if (!cached) return false;
    memcpy(dst, cached, 29);
    return true;
}

bool cwist_get_cached_date_header(char out_buf[36]) {
    const char *cached = cwist_get_cached_date_ptr();
    if (!cached) return false;
    memcpy(out_buf, cached, 30);
    out_buf[29] = '\0';
    return true;
}

/* --- Request Lifecycle --- */

/**
 * @brief Allocate and initialize a default HTTP request object.
 * @return Newly allocated request, or NULL on allocation failure.
 */
cwist_http_request *cwist_http_request_create(void) {
    cwist_arena_t *arena = cwist_arena_create(0);
    cwist_http_request *req =
        (cwist_http_request *)cwist_http_struct_alloc(arena, sizeof(cwist_http_request));
    if (!req) {
        cwist_arena_destroy(arena);
        return NULL;
    }

    req->method = CWIST_HTTP_GET; // Default
    req->path = cwist_http_sstring_create(arena);
    req->query = cwist_http_sstring_create(arena);
    req->query_params = NULL;
    req->path_params = NULL;
    req->version = cwist_http_sstring_create(arena);
    req->headers = NULL;
    req->trailers = NULL;
    req->body = cwist_http_sstring_create(arena);
    req->keep_alive = true;
    req->client_fd = -1;
    req->app = NULL;
    req->db = NULL;
    req->flash = NULL;
    req->upgraded = false;
    req->content_length = 0;
    req->stream_id = 0;
    req->private_data = NULL;
    req->endpoint_opts = CWIST_ENDPOINT_DEFAULT;
    req->arena = arena;
    req->async_conn = NULL;
    req->https_conn = NULL;
    req->h2_queue = NULL;

    // Defaults (borrowed statics; parsing overwrites them via arena/heap assign)
    cwist_sstring_borrow(req->version, "HTTP/1.1", 8);
    cwist_sstring_borrow(req->path, "/", 1);

    return req;
}

/* --- Request Data Processing */

/**
 * @brief Resolve the peer IP address for a connected client socket.
 * @param fd Connected client socket descriptor.
 * @return Heap-allocated string containing the textual IP address.
 */
/**
 * @brief Format a time_t as an HTTP-date (RFC 7231).
 * @param t Unix timestamp.
 * @param buf Output buffer.
 * @param len Buffer capacity.
 */
void cwist_http_format_date(time_t t, char *buf, size_t len) {
    struct tm tm;
    gmtime_r(&t, &tm);
    cwist_http_format_tm(&tm, buf, len);
}

/** @brief Look up an English month abbreviation, ignoring case.
 * @return Month 0..11, or -1 when @p name is not a month. */
static int http_date_month(const char *name) {
    for (int i = 0; i < 12; i++)
        if (strcasecmp(name, cwist_http_month_names[i]) == 0) return i;
    return -1;
}

/** @brief Check that a parsed weekday name is one of the English names.
 * @param name Parsed name.
 * @param full true for RFC 850 full names ("Sunday"), false for "Sun".
 * @return true when @p name is a valid weekday name. */
static bool http_date_weekday(const char *name, bool full) {
    static const char *const full_names[] = {"Sunday",   "Monday", "Tuesday", "Wednesday",
                                             "Thursday", "Friday", "Saturday"};
    for (int i = 0; i < 7; i++)
        if (strcasecmp(name, full ? full_names[i] : cwist_http_day_names[i]) == 0) return true;
    return false;
}

/**
 * @brief Parse an HTTP-date string into a time_t.
 *
 * Accepts the three forms of RFC 9110 section 5.6.7 with English names,
 * independent of the process locale: IMF-fixdate
 * ("Sun, 06 Nov 1994 08:49:37 GMT"), RFC 850 ("Sunday, 06-Nov-94 08:49:37
 * GMT"), and asctime ("Sun Nov  6 08:49:37 1994").
 *
 * @param str HTTP-date string.
 * @return Parsed timestamp, or (time_t)-1 on failure.
 */
static inline bool http_parse_2digits(const char *p, int *out) {
    unsigned int d0 = (unsigned int)(unsigned char)p[0] - (unsigned int)'0';
    unsigned int d1 = (unsigned int)(unsigned char)p[1] - (unsigned int)'0';
    if (d0 > 9u || d1 > 9u) return false;
    *out = (int)(d0 * 10u + d1);
    return true;
}

static inline bool http_parse_4digits(const char *p, int *out) {
    unsigned int d0 = (unsigned int)(unsigned char)p[0] - (unsigned int)'0';
    unsigned int d1 = (unsigned int)(unsigned char)p[1] - (unsigned int)'0';
    unsigned int d2 = (unsigned int)(unsigned char)p[2] - (unsigned int)'0';
    unsigned int d3 = (unsigned int)(unsigned char)p[3] - (unsigned int)'0';
    if (d0 > 9u || d1 > 9u || d2 > 9u || d3 > 9u) return false;
    *out = (int)(d0 * 1000u + d1 * 100u + d2 * 10u + d3);
    return true;
}

static inline bool http_date_weekday3_exact(const char *p) {
    switch (p[0]) {
        case 'S': return (p[1] == 'u' && p[2] == 'n') || (p[1] == 'a' && p[2] == 't');
        case 'M': return p[1] == 'o' && p[2] == 'n';
        case 'T': return (p[1] == 'u' && p[2] == 'e') || (p[1] == 'h' && p[2] == 'u');
        case 'W': return p[1] == 'e' && p[2] == 'd';
        case 'F': return p[1] == 'r' && p[2] == 'i';
        default: return false;
    }
}

static inline int http_date_month3_exact(const char *p) {
    switch (p[0]) {
        case 'J':
            if (p[1] == 'a' && p[2] == 'n') return 0;
            if (p[1] == 'u' && p[2] == 'n') return 5;
            if (p[1] == 'u' && p[2] == 'l') return 6;
            return -1;
        case 'F': return (p[1] == 'e' && p[2] == 'b') ? 1 : -1;
        case 'M':
            if (p[1] == 'a' && p[2] == 'r') return 2;
            if (p[1] == 'a' && p[2] == 'y') return 4;
            return -1;
        case 'A':
            if (p[1] == 'p' && p[2] == 'r') return 3;
            if (p[1] == 'u' && p[2] == 'g') return 7;
            return -1;
        case 'S': return (p[1] == 'e' && p[2] == 'p') ? 8 : -1;
        case 'O': return (p[1] == 'c' && p[2] == 't') ? 9 : -1;
        case 'N': return (p[1] == 'o' && p[2] == 'v') ? 10 : -1;
        case 'D': return (p[1] == 'e' && p[2] == 'c') ? 11 : -1;
        default: return -1;
    }
}

time_t cwist_http_parse_date(const char *str) {
    if (!str) return (time_t)-1;
    int day = 0, year = 0, hh = 0, mm = 0, ss = 0, month = -1;
    bool parsed = false;
    /* Fast path: fixed-width 29-byte IMF-fixdate ("Sun, 06 Nov 1994 08:49:37 GMT"). */
    if (strnlen(str, 30) == 29 &&
        str[3] == ',' && str[4] == ' ' && str[7] == ' ' && str[11] == ' ' &&
        str[16] == ' ' && str[19] == ':' && str[22] == ':' && str[25] == ' ' &&
        str[26] == 'G' && str[27] == 'M' && str[28] == 'T' &&
        http_date_weekday3_exact(str) &&
        http_parse_2digits(str + 5, &day) &&
        http_parse_4digits(str + 12, &year) &&
        http_parse_2digits(str + 17, &hh) &&
        http_parse_2digits(str + 20, &mm) &&
        http_parse_2digits(str + 23, &ss)) {
        month = http_date_month3_exact(str + 8);
        if (month >= 0) parsed = true;
    }
    if (!parsed) {
        char wday[12], mon[4], zone[4];
        int used = -1;
        if (sscanf(str, "%11[A-Za-z], %2d %3[A-Za-z] %4d %2d:%2d:%2d %3[A-Z]%n", wday, &day, mon,
                   &year, &hh, &mm, &ss, zone, &used) == 8 &&
            str[used] == '\0' && strcmp(zone, "GMT") == 0 && http_date_weekday(wday, false)) {
            /* IMF-fixdate */
        } else if (used = -1, sscanf(str, "%11[A-Za-z], %2d-%3[A-Za-z]-%2d %2d:%2d:%2d %3[A-Z]%n",
                                     wday, &day, mon, &year, &hh, &mm, &ss, zone, &used) == 8 &&
                                  str[used] == '\0' && strcmp(zone, "GMT") == 0 &&
                                  http_date_weekday(wday, true)) {
            /* RFC 850: two-digit year; RFC 9110 reads years more than 50 years
             * ahead as the past, which with a 1970 epoch means < 70 is 20xx. */
            year += year < 70 ? 2000 : 1900;
        } else if (used = -1, sscanf(str, "%3[A-Za-z] %3[A-Za-z] %2d %2d:%2d:%2d %4d%n", wday, mon,
                                     &day, &hh, &mm, &ss, &year, &used) == 7 &&
                                  str[used] == '\0' && http_date_weekday(wday, false)) {
            /* asctime */
        } else {
            return (time_t)-1;
        }
        month = http_date_month(mon);
    }
    if (month < 0 || day < 1 || day > 31 || year < 1970 || hh > 23 || mm > 59 || ss > 60 ||
        hh < 0 || mm < 0 || ss < 0)
        return (time_t)-1;
    /* timegm() normalizes impossible dates ("31 Feb" becomes 3 March), so
     * check the day against the month first (#966). */
    static const int month_days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    if (day > month_days[month] + (month == 1 && leap ? 1 : 0)) return (time_t)-1;
    struct tm tm = {0};
    tm.tm_year = year - 1900;
    tm.tm_mon = month;
    tm.tm_mday = day;
    tm.tm_hour = hh;
    tm.tm_min = mm;
    tm.tm_sec = ss;
    return timegm(&tm);
}

cwist_sstring *cwist_http_client_ip_from_sockaddr(const struct sockaddr *addr) {
#ifndef CWIST_PLATFORM_NO_SOCKETS
    if (!addr) return NULL;
    char ip[INET6_ADDRSTRLEN];
    int family = addr->sa_family;
    const void *src = NULL;
    if (family == AF_INET) {
        src = &((const struct sockaddr_in *)addr)->sin_addr;
    } else if (family == AF_INET6) {
        const struct in6_addr *v6 = &((const struct sockaddr_in6 *)addr)->sin6_addr;
        if (IN6_IS_ADDR_V4MAPPED(v6)) {
            family = AF_INET;
            src = (const unsigned char *)v6 + 12;
        } else {
            src = v6;
        }
    } else {
        return NULL;
    }
    if (!inet_ntop(family, src, ip, sizeof(ip))) return NULL;
    cwist_sstring *s = cwist_sstring_create();
    if (s) cwist_sstring_assign(s, ip);
    return s;
#else
    (void)addr;
    return NULL;
#endif
}

cwist_sstring *cwist_get_client_ip_from_fd(int fd) {
#ifndef CWIST_PLATFORM_NO_SOCKETS
    if (fd >= 0) {
        struct sockaddr_storage addr;
        socklen_t len = sizeof(addr);
        if (getpeername(fd, (struct sockaddr *)&addr, &len) == 0)
            return cwist_http_client_ip_from_sockaddr((const struct sockaddr *)&addr);
    }
#else
    (void)fd;
#endif
    return NULL;
}

cwist_sstring *cwist_http_request_client_ip(const cwist_http_request *req) {
    if (!req) return NULL;
#ifdef CWIST_HTTP3
    if (req->version && req->version->data && strcmp(req->version->data, "HTTP/3") == 0)
        return cwist_http3_request_client_ip(req);
#endif
    return cwist_get_client_ip_from_fd(req->client_fd);
}

/**
 * @brief Destroy a parsed HTTP request and all nested allocations it owns.
 * @param req Request object to destroy.
 */
void cwist_http_request_destroy(cwist_http_request *req) {
    if (req) {
        cwist_arena_t *arena = (cwist_arena_t *)req->arena;
        cwist_sstring_destroy(req->path);
        cwist_sstring_destroy(req->query);
        cwist_query_map_destroy(req->query_params);
        cwist_query_map_destroy(req->path_params);
        cwist_sstring_destroy(req->version);
        cwist_sstring_destroy(req->body);
        cwist_query_map_destroy(req->flash);
        cwist_session_destroy(req->session);
        cwist_free(req->csrf_token);
        cwist_http_header_free_all(req->headers);
        cwist_http_header_free_all(req->trailers);
        if (!arena || !cwist_arena_owns(arena, req)) {
            cwist_free(req);
        }
        /* Releases every arena-carved struct (request, sstrings, header
         * nodes) in one shot; heap-owned buffers were freed above. */
        cwist_arena_destroy(arena);
    }
}

/* --- Response Lifecycle --- */

/**
 * @brief Release any file-stream state attached to a response.
 * @param res Response object whose streaming fields should be reset.
 */
static void cwist_http_response_release_file_stream(cwist_http_response *res) {
    if (!res || !res->use_file_stream) return;
    if (res->file_stream_auto_close && res->file_stream_fd >= 0) {
        close(res->file_stream_fd);
    }
    res->use_file_stream = false;
    res->file_stream_fd = -1;
    res->file_stream_len = 0;
    res->file_stream_offset = 0;
    res->file_stream_auto_close = false;
}

/**
 * @brief Release any zero-copy pointer-body cleanup hook attached to a response.
 * @param res Response object whose pointer-body state should be reset.
 */
static void cwist_http_response_release_ptr_body(cwist_http_response *res) {
    if (!res || !res->is_ptr_body) return;
    if (res->ptr_body_cleanup && res->ptr_body) {
        res->ptr_body_cleanup(res->ptr_body, res->ptr_body_len, res->ptr_body_cleanup_ctx);
    }
    res->is_ptr_body = false;
    res->ptr_body = NULL;
    res->ptr_body_len = 0;
    res->ptr_body_cleanup = NULL;
    res->ptr_body_cleanup_ctx = NULL;
}

/**
 * @brief Allocate and initialize a default HTTP response object.
 * @return Newly allocated response, or NULL on allocation failure.
 */
/**
 * @brief Shared allocator for cwist_http_response_create{,_in_arena}.
 * @param arena Arena to carve from (NULL allocates from the heap).
 * @param arena_borrowed true when the arena is owned by the caller.
 * @return Newly initialized response, or NULL on allocation failure.
 */
static cwist_http_response *cwist_http_response_create_impl(cwist_arena_t *arena,
                                                            bool arena_borrowed) {
    cwist_http_response *res =
        (cwist_http_response *)cwist_http_struct_alloc(arena, sizeof(cwist_http_response));
    if (!res) return NULL;

    res->version = cwist_http_sstring_create(arena);
    res->status_code = CWIST_HTTP_OK;
    res->status_text = cwist_http_sstring_create(arena);
    res->headers = NULL;
    res->body = cwist_http_sstring_create(arena);
    res->endpoint_opts = CWIST_ENDPOINT_DEFAULT;
    res->keep_alive = true;
    res->is_ptr_body = false;
    res->ptr_body = NULL;
    res->ptr_body_len = 0;
    res->ptr_body_cleanup = NULL;
    res->ptr_body_cleanup_ctx = NULL;
    res->use_file_stream = false;
    res->file_stream_fd = -1;
    res->file_stream_len = 0;
    res->file_stream_offset = 0;
    res->file_stream_auto_close = false;
    res->stream_mode = false;
    res->stream_ended = false;
    res->stream_failed = false;
    res->stream_buf = cwist_http_sstring_create(arena);
    res->stream_flushed = 0;
    res->stream_sink = NULL;
    res->stream_sink_ctx = NULL;
    res->stream_head_sent = false;
    res->arena = arena;
    res->arena_borrowed = arena_borrowed;

    // Defaults (borrowed statics; handlers may overwrite via regular assign)
    cwist_sstring_borrow(res->version, "HTTP/1.1", 8);
    cwist_sstring_borrow(res->status_text, "OK", 2);

    return res;
}

/**
 * @brief Allocate a response backed by its own arena.
 * @return Newly allocated response, or NULL on failure.
 */
cwist_http_response *cwist_http_response_create(void) {
    cwist_arena_t *arena = cwist_arena_create(0);
    cwist_http_response *res = cwist_http_response_create_impl(arena, false);
    if (!res) {
        cwist_arena_destroy(arena);
        return NULL;
    }
    return res;
}

/**
 * @brief Allocate a response carved from a caller-owned arena.
 * @param arena Arena to allocate from; NULL falls back to
 *        cwist_http_response_create().
 */
cwist_http_response *cwist_http_response_create_in_arena(void *arena) {
    if (!arena) return cwist_http_response_create();
    return cwist_http_response_create_impl((cwist_arena_t *)arena, true);
}

/**
 * @brief Destroy an HTTP response and release any attached body resources.
 * @param res Response object to destroy.
 */
void cwist_http_response_destroy(cwist_http_response *res) {
    if (res) {
        cwist_async_forget_response(res);
        cwist_arena_t *arena = (cwist_arena_t *)res->arena;
        cwist_http_response_release_ptr_body(res);
        cwist_http_response_release_file_stream(res);
        cwist_sstring_destroy(res->version);
        cwist_sstring_destroy(res->status_text);
        cwist_sstring_destroy(res->body);
        cwist_sstring_destroy(res->stream_buf);
        cwist_http_header_free_all(res->headers);
        cwist_free(res->alt_svc);
        /* Snapshot before the possible free: when the arena was full the
         * struct fell back to the heap, so res may be freed below and any
         * later field read is a use-after-free. */
        bool borrowed = res->arena_borrowed;
        if (!arena || !cwist_arena_owns(arena, res)) {
            cwist_free(res);
        }
        if (!borrowed) {
            cwist_arena_destroy(arena);
        }
    }
}

/**
 * @brief Attach an unmanaged zero-copy body pointer to a response.
 * @param res Response object to modify.
 * @param ptr External body pointer.
 * @param len Length of the external body in bytes.
 */
void cwist_http_response_set_body_ptr(cwist_http_response *res, const void *ptr, size_t len) {
    cwist_http_response_set_body_ptr_managed(res, ptr, len, NULL, NULL);
}

/**
 * @brief Attach a managed zero-copy body pointer and optional cleanup hook to a response.
 * @param res Response object to modify.
 * @param ptr External body pointer.
 * @param len Length of the external body in bytes.
 * @param cleanup Optional cleanup callback for the body pointer.
 * @param ctx Opaque context forwarded to the cleanup callback.
 */
void cwist_http_response_set_body_ptr_managed(cwist_http_response *res, const void *ptr, size_t len,
                                              cwist_http_body_cleanup_fn cleanup, void *ctx) {
    if (!res || (!ptr && len > 0)) return;
    cwist_http_response_release_file_stream(res);
    cwist_http_response_release_ptr_body(res);
    res->is_ptr_body = true;
    res->ptr_body = ptr;
    res->ptr_body_len = len;
    res->ptr_body_cleanup = cleanup;
    res->ptr_body_cleanup_ctx = ctx;
}

/* --- Field accessors (stable ABI surface for language bindings) --- */

static const char *http_sstring_view(const cwist_sstring *str, size_t *out_len) {
    if (!str || !str->data) {
        if (out_len) *out_len = 0;
        return NULL;
    }
    if (out_len) *out_len = str->size;
    return str->data;
}

cwist_http_method_t cwist_http_request_method(const cwist_http_request *req) {
    return req ? req->method : CWIST_HTTP_UNKNOWN;
}

const char *cwist_http_request_path(const cwist_http_request *req, size_t *out_len) {
    return http_sstring_view(req ? req->path : NULL, out_len);
}

const char *cwist_http_request_query(const cwist_http_request *req, size_t *out_len) {
    const char *q = http_sstring_view(req ? req->query : NULL, out_len);
    if (q && q[0] == '\0') q = NULL;
    return q;
}

const char *cwist_http_request_version(const cwist_http_request *req, size_t *out_len) {
    return http_sstring_view(req ? req->version : NULL, out_len);
}

const char *cwist_http_request_body(const cwist_http_request *req, size_t *out_len) {
    const char *b = http_sstring_view(req ? req->body : NULL, out_len);
    if (!b && req && req->body) b = "";
    return b;
}

const char *cwist_http_request_header(const cwist_http_request *req, const char *name) {
    if (!req || !name) return NULL;
    return cwist_http_header_get(req->headers, name);
}

size_t cwist_http_request_foreach_header(const cwist_http_request *req,
                                         cwist_http_header_visit_fn fn, void *ctx) {
    if (!req || !fn) return 0;
    size_t n = 0;
    for (const cwist_http_header_node *h = req->headers; h; h = h->next) {
        if (!h->key || !h->key->data) continue;
        const char *v = (h->value && h->value->data) ? h->value->data : "";
        size_t vlen = (h->value && h->value->data) ? h->value->size : 0;
        n++;
        if (fn(ctx, h->key->data, h->key->size, v, vlen) != 0) break;
    }
    return n;
}

const char *cwist_http_request_query_param(const cwist_http_request *req, const char *name) {
    if (!req || !name || !req->query_params) return NULL;
    return cwist_query_map_get(req->query_params, name);
}

const char *cwist_http_request_path_param(const cwist_http_request *req, const char *name) {
    if (!req || !name || !req->path_params) return NULL;
    return cwist_query_map_get(req->path_params, name);
}

struct cwist_app *cwist_http_request_app(const cwist_http_request *req) {
    return req ? req->app : NULL;
}

cwist_db *cwist_http_request_db(const cwist_http_request *req) {
    return req ? req->db : NULL;
}

cwist_http_status_t cwist_http_response_status(const cwist_http_response *res) {
    return res ? res->status_code : (cwist_http_status_t)0;
}

void cwist_http_response_set_status(cwist_http_response *res, cwist_http_status_t status) {
    if (res) res->status_code = status;
}

int cwist_http_response_set_body(cwist_http_response *res, const void *data, size_t len) {
    if (!res || !res->body || (!data && len > 0)) return -1;
    /* Copy first: data may point into the current (zero-copy) body. */
    cwist_error_t err = cwist_sstring_assign_len(res->body, data ? (const char *)data : "", len);
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    if (!ok) return -1;
    cwist_http_response_release_file_stream(res);
    cwist_http_response_release_ptr_body(res);
    return 0;
}

const void *cwist_http_response_body(const cwist_http_response *res, size_t *out_len) {
    if (res && res->is_ptr_body) {
        if (out_len) *out_len = res->ptr_body_len;
        return res->ptr_body ? res->ptr_body : "";
    }
    return http_sstring_view(res ? res->body : NULL, out_len);
}

const char *cwist_http_response_header(const cwist_http_response *res, const char *name) {
    if (!res || !name) return NULL;
    return cwist_http_header_get(res->headers, name);
}

/**
 * @brief Set the Alt-Svc header value for HTTP/3 upgrade advertisement.
 * @param res Response object to modify.
 * @param alt_svc Alt-Svc header value (e.g., `h3=":443"; ma=86400`).
 *        Pass NULL to clear any previously set value.
 */
void cwist_http_response_set_alt_svc(cwist_http_response *res, const char *alt_svc) {
    if (!res || !cwist_http_alt_svc_is_safe(alt_svc)) return;
    if (res->alt_svc) {
        cwist_free(res->alt_svc);
        res->alt_svc = NULL;
    }
    if (alt_svc) {
        res->alt_svc = cwist_strdup(alt_svc);
    }
}

// ... (request parsing omitted) ...

/**
 * @brief Detect whether a header list already defines Content-Length.
 * @param headers Header linked list to scan.
 * @return 1 when a Content-Length header is present, otherwise 0.
 */
int headers_have_content_length(cwist_http_header_node *headers) {
    cwist_http_header_node *curr = headers;
    while (curr) {
        if (curr->key && curr->key->data && strcasecmp(curr->key->data, "Content-Length") == 0) {
            return 1;
        }
        curr = curr->next;
    }
    return 0;
}

/**
 * @brief Serialize the HTTP status line and headers into a caller-provided buffer.
 * @param res Response object to serialize.
 * @param buf Destination buffer for the header block.
 * @param buf_size Total capacity of @p buf in bytes.
 * @return Number of bytes written, or 0 when the complete block does not fit.
 */
/**
 * @brief Whether a status code may end an HTTP/1 exchange.
 *
 * RFC 9112 section 4 requires a three-digit status-code and RFC 9110 section
 * 15 keeps 1xx informational. 101 is accepted only for a protocol upgrade.
 */
static bool http1_final_status_valid(const cwist_http_response *res) {
    if (res->status_code >= 200 && res->status_code <= 999) return true;
    return res->status_code == CWIST_HTTP_SWITCHING_PROTOCOLS &&
           cwist_http_header_get(res->headers, "Upgrade") != NULL;
}

static bool http_te_value_ends_chunked(const char *val, size_t len) {
    if (!val || len == 0) return false;
    size_t end = len;
    while (end > 0 && (val[end - 1] == ' ' || val[end - 1] == '\t' || val[end - 1] == ',')) {
        end--;
    }
    if (end == 0) return false;
    size_t start = end;
    while (start > 0 && val[start - 1] != ',') start--;
    while (start < end && (val[start] == ' ' || val[start] == '\t')) start++;
    return (end - start == 7) && http_ascii_ieq_len(val + start, "chunked", 7);
}

static size_t serialize_headers(cwist_http_response *res, char *buf, size_t buf_size) {
    /* The same final-status policy as HTTP/2 and HTTP/3. */
    bool status_coerced = false;
    if (!http1_final_status_valid(res)) {
        CWIST_LOG_WARN("[HTTP/1] invalid final status %d; coercing to 500", res->status_code);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        status_coerced = true;
    }
    /* HTTP/1.0 peers keep HTTP/1.0 framing (no chunked coding), but the
     * status-line names the highest version CWIST implements (RFC 9112
     * section 2.5). */
    const bool http10 = res->version && res->version->data && res->version->size == 8 &&
                        memcmp(res->version->data, "HTTP/1.0", 8) == 0;
    const bool bodyless = CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code);
    size_t body_len = 0;
    if (!bodyless) {
        if (res->use_file_stream) {
            body_len = res->file_stream_len;
        } else if (res->is_ptr_body) {
            body_len = res->ptr_body_len;
        } else if (res->body) {
            body_len = res->body->size;
        }
    }

    /* Fast path for default HTTP/1.1 200 OK responses and responses whose
     * only custom header is a common Content-Type. Streamed responses take
     * the general path: chunked mode needs Transfer-Encoding. */
    if (res->status_code == 200 && !res->alt_svc && !res->stream_mode && !http10 &&
        buf_size >= 160) {
        static const char status_prefix[] = "HTTP/1.1 200 OK\r\nContent-Length: ";
        static const char text_prefix[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: ";
        static const char json_prefix[] =
            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ";
        const char *prefix = res->headers ? NULL : status_prefix;
        size_t prefix_len = sizeof(status_prefix) - 1;
        if (res->headers && !res->headers->next && res->headers->key && res->headers->value &&
            res->headers->key->size == 12 &&
            http_ascii_ieq_len(res->headers->key->data, "content-type", 12)) {
            const cwist_sstring *value = res->headers->value;
            if (value->size == 10 && memcmp(value->data, "text/plain", 10) == 0) {
                prefix = text_prefix;
                prefix_len = sizeof(text_prefix) - 1;
            } else if (value->size == 16 && memcmp(value->data, "application/json", 16) == 0) {
                prefix = json_prefix;
                prefix_len = sizeof(json_prefix) - 1;
            }
        }
        if (!prefix) goto general_headers;
        memcpy(buf, prefix, prefix_len);
        size_t offset = prefix_len;

        /* Fast integer to ascii without snprintf overhead */
        char num_buf[20];
        size_t num_len = 0;
        char *p = http_format_u64_dec((uint64_t)body_len, num_buf, &num_len);
        memcpy(buf + offset, p, num_len);
        offset += num_len;

        if (cwist_copy_cached_date_header(buf + offset + 8)) {
            memcpy(buf + offset, "\r\nDate: ", 8);
            offset += 37;
        }

        if (res->keep_alive) {
            static const char conn_ka[] = "\r\nConnection: keep-alive\r\n\r\n";
            memcpy(buf + offset, conn_ka, sizeof(conn_ka) - 1);
            offset += sizeof(conn_ka) - 1;
        } else {
            static const char conn_cl[] = "\r\nConnection: close\r\n\r\n";
            memcpy(buf + offset, conn_cl, sizeof(conn_cl) - 1);
            offset += sizeof(conn_cl) - 1;
        }
        return offset;
    }

general_headers:
    size_t offset = 0;

    // Status Line
    const char *status_txt =
        (res->status_text && res->status_text->data) ? res->status_text->data : NULL;
    /* Default status_text is the borrowed "OK"; when a handler only changed
     * the numeric code, emit the standard reason phrase for that code. */
    if (!status_txt || status_coerced ||
        (res->status_code != CWIST_HTTP_OK && strcmp(status_txt, "OK") == 0)) {
        const char *reason = cwist_http_status_reason(res->status_code);
        if (reason) status_txt = reason;
    }
    if (!status_txt) status_txt = "OK";
    /* Hand-rolled status line (version SP code SP reason CRLF): snprintf
     * here showed up hot because every non-fast-path response pays it. */
    {
        const char *version =
            (res->version && res->version->data && !http10) ? res->version->data : "HTTP/1.1";
        const size_t vlen = strlen(version);
        const size_t rlen = strlen(status_txt);
        char code_buf[20];
        size_t code_len = 0;
        char *cp = http_format_u64_dec((uint64_t)(unsigned int)res->status_code, code_buf,
                                       &code_len);
        if (offset + vlen + 1 + code_len + 1 + rlen + 2 > buf_size) return 0;
        memcpy(buf + offset, version, vlen);
        offset += vlen;
        buf[offset++] = ' ';
        memcpy(buf + offset, cp, code_len);
        offset += code_len;
        buf[offset++] = ' ';
        memcpy(buf + offset, status_txt, rlen);
        offset += rlen;
        buf[offset++] = '\r';
        buf[offset++] = '\n';
    }

    // Headers: memcpy with known sstring lengths (no snprintf/strlen overhead),
    // detecting Date/Content-Length/Connection in the same single pass with a
    // length + first-byte filter before falling back to strcasecmp.
    // RFC 9112 sections 6.1 & 6.3: never emit Transfer-Encoding for HTTP/1.0,
    // never emit both Transfer-Encoding and Content-Length, and always suppress
    // Content-Length on streamed responses (whose wire framing is chunked on
    // HTTP/1.1 or close-delimited on HTTP/1.0).
    bool list_has_te = false;
    if (!bodyless && !http10 && !res->stream_mode) {
        for (cwist_http_header_node *h = res->headers; h; h = h->next) {
            if (h->key && h->key->data && h->value && h->value->data && h->key->size == 17 &&
                (h->key->data[0] == 'T' || h->key->data[0] == 't') &&
                http_ascii_ieq_len(h->key->data, "transfer-encoding", 17) &&
                cwist_http_header_value_is_safe_len(h->value->data, h->value->size) &&
                http_te_value_ends_chunked(h->value->data, h->value->size)) {
                list_has_te = true;
                break;
            }
        }
    }
    bool have_date = false, have_clen = false, have_conn = false, have_te = false;
    cwist_http_header_node *curr = res->headers;
    while (curr) {
        if (curr->key->data && curr->value->data) {
            size_t klen = curr->key->size;
            size_t vlen = curr->value->size;
            if (!cwist_http_header_name_is_safe_len(curr->key->data, klen) ||
                !cwist_http_header_value_is_safe_len(curr->value->data, vlen)) {
                curr = curr->next;
                continue;
            }
            char k0 = curr->key->data[0];
            bool is_cl = klen == 14 && (k0 == 'C' || k0 == 'c') &&
                         http_ascii_ieq_len(curr->key->data, "content-length", 14);
            bool is_te = klen == 17 && (k0 == 'T' || k0 == 't') &&
                         http_ascii_ieq_len(curr->key->data, "transfer-encoding", 17);
            bool suppress_cl = is_cl && ((bodyless && res->status_code != 304) ||
                                         (!bodyless && (res->stream_mode || list_has_te)));
            bool suppress_te =
                is_te && (bodyless || http10 || !http_te_value_ends_chunked(curr->value->data, vlen));
            if (suppress_cl || suppress_te) {
                curr = curr->next;
                continue;
            }
            if (offset + klen + 2 + vlen + 2 > buf_size) return 0;
            memcpy(buf + offset, curr->key->data, klen);
            buf[offset + klen] = ':';
            buf[offset + klen + 1] = ' ';
            memcpy(buf + offset + klen + 2, curr->value->data, vlen);
            buf[offset + klen + 2 + vlen] = '\r';
            buf[offset + klen + 2 + vlen + 1] = '\n';
            offset += klen + vlen + 4;
            if (klen == 4 && (k0 == 'D' || k0 == 'd')) {
                if (http_ascii_ieq_len(curr->key->data, "date", 4)) have_date = true;
            } else if (is_cl) {
                have_clen = true;
            } else if (klen == 10 && (k0 == 'C' || k0 == 'c')) {
                if (http_ascii_ieq_len(curr->key->data, "connection", 10)) have_conn = true;
            } else if (is_te) {
                have_te = true;
            }
        }
        curr = curr->next;
    }

    if (!have_date) {
        if (offset + 37 <= buf_size) {
            if (cwist_copy_cached_date_header(buf + offset + 6)) {
                memcpy(buf + offset, "Date: ", 6);
                buf[offset + 35] = '\r';
                buf[offset + 36] = '\n';
                offset += 37;
            }
        } else {
            char date_str[36];
            if (cwist_get_cached_date_header(date_str)) return 0;
        }
    }

    if (!bodyless && res->stream_mode && !http10 && !have_te) {
        static const char te_chunked[] = "Transfer-Encoding: chunked\r\n";
        if (offset + sizeof(te_chunked) - 1 > buf_size) return 0;
        memcpy(buf + offset, te_chunked, sizeof(te_chunked) - 1);
        offset += sizeof(te_chunked) - 1;
    }

    if (res->status_code == CWIST_HTTP_RESET_CONTENT) {
        /* RFC 9110 section 15.3.6: a 205 carries no content, and RFC 9112
         * section 6.3 exempts only 1xx, 204 and 304 from framing, so say
         * Content-Length: 0 or the client reads until the close. Any
         * handler-set Content-Length was dropped above. */
        static const char cl_zero[] = "Content-Length: 0\r\n";
        if (offset + sizeof(cl_zero) - 1 > buf_size) return 0;
        memcpy(buf + offset, cl_zero, sizeof(cl_zero) - 1);
        offset += sizeof(cl_zero) - 1;
    }

    if (!bodyless && !have_clen && !have_te && !res->stream_mode) {
        /* Fast integer to ascii without snprintf overhead */
        char num_buf[20];
        size_t num_len = 0;
        char *p = http_format_u64_dec((uint64_t)body_len, num_buf, &num_len);
        if (offset + 16 + num_len + 2 > buf_size) return 0;
        memcpy(buf + offset, "Content-Length: ", 16);
        memcpy(buf + offset + 16, p, num_len);
        buf[offset + 16 + num_len] = '\r';
        buf[offset + 16 + num_len + 1] = '\n';
        offset += 16 + num_len + 2;
    }

    if (!have_conn) {
        if (res->keep_alive) {
            static const char conn_ka[] = "Connection: keep-alive\r\n";
            if (offset + sizeof(conn_ka) - 1 > buf_size) return 0;
            memcpy(buf + offset, conn_ka, sizeof(conn_ka) - 1);
            offset += sizeof(conn_ka) - 1;
        } else {
            static const char conn_cl[] = "Connection: close\r\n";
            if (offset + sizeof(conn_cl) - 1 > buf_size) return 0;
            memcpy(buf + offset, conn_cl, sizeof(conn_cl) - 1);
            offset += sizeof(conn_cl) - 1;
        }
    }

    if (res->alt_svc) {
        if (!cwist_http_alt_svc_is_safe(res->alt_svc)) return 0;
        if (offset >= buf_size) return 0;
        int n = snprintf(buf + offset, buf_size - offset, "Alt-Svc: %s\r\n", res->alt_svc);
        if (n < 0 || (size_t)n >= buf_size - offset) return 0;
        offset += (size_t)n;
    }

    if (offset + 2 > buf_size) return 0;
    buf[offset++] = '\r';
    buf[offset++] = '\n';
    return offset;
}

/* Largest response header block the send paths build on the heap when it
 * does not fit the CWIST_HTTP_MAX_HEADER_SIZE stack buffer (#1585). */
#define HTTP_RESPONSE_HEADER_HEAP_MAX (256u * 1024u)

/**
 * @brief Header block that stands in for one that cannot be serialized.
 *
 * Status 500 with Content-Length: 0 and Connection: close. Clears/releases the
 * response body so a bare 500 fallback never transmits the original payload
 * after stripping Content-Type, CSP, Set-Cookie, or CORS headers (#1927).
 */
static size_t http_serialize_headers_overflow(cwist_http_response *res, char *buf,
                                              size_t buf_size) {
    cwist_http_response_release_ptr_body(res);
    cwist_http_response_release_file_stream(res);
    if (res->body) res->body->size = 0;
    if (res->stream_buf) {
        res->stream_buf->size = 0;
        res->stream_flushed = 0;
    }
    res->stream_mode = false;
    res->status_code = CWIST_HTTP_INTERNAL_ERROR;
    static const char k_500[] =
        "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    size_t len = sizeof(k_500) - 1;
    if (len > buf_size) return 0;
    memcpy(buf, k_500, len);
    res->keep_alive = false;
    return len;
}

size_t cwist_http_serialize_headers_alloc(cwist_http_response *res, char *buf, size_t buf_size,
                                          char **heap_out) {
    *heap_out = NULL;
    size_t n = serialize_headers(res, buf, buf_size);
    if (n) return n;
    /* Upper bound of the general path: status line, every header line, and
     * the Date, framing, Connection and Alt-Svc lines it may add. */
    size_t need = 512;
    if (res->status_text && res->status_text->data) need += res->status_text->size;
    if (res->alt_svc) need += strlen(res->alt_svc) + 16;
    for (cwist_http_header_node *h = res->headers; h && need <= HTTP_RESPONSE_HEADER_HEAP_MAX;
         h = h->next) {
        if (h->key && h->key->data && h->value && h->value->data)
            need += h->key->size + h->value->size + 4;
    }
    if (need <= HTTP_RESPONSE_HEADER_HEAP_MAX) {
        char *heap = cwist_alloc(need);
        if (heap) {
            n = serialize_headers(res, heap, need);
            if (n) {
                *heap_out = heap;
                return n;
            }
            cwist_free(heap);
        }
    }
    CWIST_LOG_WARN("[HTTP/1] response header block cannot be serialized; sending 500");
    return http_serialize_headers_overflow(res, buf, buf_size);
}

/**
 * @brief Serialize the status line and headers into a caller-provided buffer.
 *
 * Non-static wrapper around serialize_headers() so the TLS send path can
 * stream headers and body separately instead of materializing one blob.
 *
 * @param res Response object to serialize.
 * @param buf Destination buffer for the header block.
 * @param buf_size Total capacity of @p buf in bytes.
 * @return Number of bytes written, or 0 when the complete block does not fit.
 */
size_t cwist_http_serialize_headers(cwist_http_response *res, char *buf, size_t buf_size) {
    return serialize_headers(res, buf, buf_size);
}

#ifndef CWIST_PLATFORM_NO_SOCKETS /* socket send paths; in-memory dispatch serializes instead */
#include <sys/uio.h> // For writev and BSD sendfile

/* --- Optional TCP_CORK coalescing layer (cleartext HTTP/1.1) -------------
 * Enabled at runtime with CWIST_USE_TCP_CORK=1, no source changes needed.
 * While corked, headers + body + file bytes accumulate into full segments;
 * instead of flushing everything in one giant clump, the file path flushes
 * every CWIST_TCP_CORK_BURST bytes (default 256 KiB), which is what keeps
 * high-RTT links fed without head-of-queue clumping. TLS is unaffected
 * (records are sealed above the TCP layer, so cork buys nothing there). */
#if defined(__linux__) && defined(TCP_CORK)
#define CWIST_TCP_CORK_DEFAULT_BURST (256 * 1024)

/**
 * @brief Runtime toggle for the TCP_CORK coalescing layer (Linux only).
 * @return true when CWIST_USE_TCP_CORK is set to a positive value; always
 *         false on other platforms.
 */
bool cwist_tcp_cork_enabled(void) {
    static _Atomic int enabled = -1;
    int cached = atomic_load_explicit(&enabled, memory_order_relaxed);
    if (cached < 0) {
        const char *env = getenv("CWIST_USE_TCP_CORK");
        if (env && *env) {
            char *end = NULL;
            long v = strtol(env, &end, 10);
            cached = (end != env && *end == '\0' && v > 0) ? 1 : 0;
        } else {
            cached = 0;
        }
        atomic_store_explicit(&enabled, cached, memory_order_relaxed);
    }
    return cached == 1;
}

/**
 * @brief TCP_CORK flush burst size in bytes.
 * @return The CWIST_TCP_CORK_BURST env value (minimum 16 KiB) or the default.
 */
static size_t cwist_tcp_cork_burst(void) {
    static _Atomic size_t burst = 0;
    size_t cached = atomic_load_explicit(&burst, memory_order_relaxed);
    if (cached == 0) {
        const char *env = getenv("CWIST_TCP_CORK_BURST");
        long v = 0;
        if (env && *env) {
            char *end = NULL;
            long tmp = strtol(env, &end, 10);
            if (end != env && *end == '\0') v = tmp;
        }
        cached = (v >= 16384) ? (size_t)v : (size_t)CWIST_TCP_CORK_DEFAULT_BURST;
        atomic_store_explicit(&burst, cached, memory_order_relaxed);
    }
    return cached;
}

/**
 * @brief Set or clear TCP_CORK on a socket.
 * @return setsockopt(2) result (0 on success).
 */
static int cwist_tcp_cork_set(int fd, bool on) {
    int v = on ? 1 : 0;
    return setsockopt(fd, IPPROTO_TCP, TCP_CORK, &v, sizeof(v));
}

/** Flush pending corked bytes, then re-cork: a burst boundary. */
static void cwist_tcp_cork_flush(int fd) {
    cwist_tcp_cork_set(fd, false);
    cwist_tcp_cork_set(fd, true);
}
#else
/**
 * @brief TCP_CORK coalescing stub for platforms without TCP_CORK.
 * @return Always false.
 */
bool cwist_tcp_cork_enabled(void) {
    return false;
}
#endif

/* Match https.c total write deadline (5 min) while bounding each poll stall
 * to CWIST_HTTP_TIMEOUT_MS (30 s). */
#define CWIST_HTTP_WRITE_TOTAL_TIMEOUT_MS 300000u

static uint64_t cwist_http_now_ms(void) {
    struct timespec ts = {0};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int cwist_http_write_wait_ms(uint64_t deadline_ms) {
    uint64_t now_ms = cwist_http_now_ms();
    if (now_ms >= deadline_ms) return 0;
    uint64_t rem = deadline_ms - now_ms;
    if (rem > (uint64_t)CWIST_HTTP_TIMEOUT_MS) rem = (uint64_t)CWIST_HTTP_TIMEOUT_MS;
    return (int)rem;
}

/**
 * @brief Send an entire iovec over a (possibly non-blocking) socket.
 * Handles EINTR, EAGAIN/EWOULDBLOCK with POLLOUT polling, partial writes,
 * and enforces a total monotonic write deadline.
 * @return 0 on success, -1 on fatal error or timeout.
 */
static int cwist_http_sendmsg_all(int fd, struct iovec *iov, int iovcnt, int flags) {
    const uint64_t deadline_ms = cwist_http_now_ms() + CWIST_HTTP_WRITE_TOTAL_TIMEOUT_MS;
#ifdef CWIST_WASI_SOCKETS
    /* wasi:sockets (0.2) has no sendmsg(2): coalesce the iov into a single
     * buffer and drive plain send(). Response iovs are small (headers + one
     * body segment), so the copy is cheap. */
    size_t total = 0;
    for (int i = 0; i < iovcnt; i++) {
        if (iov[i].iov_len > SIZE_MAX - total) return -1;
        total += iov[i].iov_len;
    }
    char *buf = cwist_alloc(total ? total : 1);
    if (!buf) return -1;
    size_t off = 0;
    for (int i = 0; i < iovcnt; i++) {
        if (iov[i].iov_len > 0) {
            if (!iov[i].iov_base) {
                cwist_free(buf);
                return -1;
            }
            memcpy(buf + off, iov[i].iov_base, iov[i].iov_len);
            off += iov[i].iov_len;
        }
    }
    size_t sent = 0;
    int rc = -1;
    while (sent < total) {
        if (cwist_http_now_ms() >= deadline_ms) goto wasi_done;
        ssize_t n = send(fd, buf + sent, total - sent, flags);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                int wait_ms = cwist_http_write_wait_ms(deadline_ms);
                if (wait_ms <= 0) goto wasi_done;
                struct pollfd pfd = {.fd = fd, .events = POLLOUT};
                int pr = poll(&pfd, 1, wait_ms);
                if (pr <= 0) goto wasi_done;
                if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) goto wasi_done;
                continue;
            }
            goto wasi_done;
        }
        if (n == 0) goto wasi_done;
        sent += (size_t)n;
    }
    rc = 0;
wasi_done:
    cwist_free(buf);
    return rc;
#elif !defined(CWIST_PLATFORM_NO_SOCKETS)
    /* Speculative zero-latency fast-path attempt:
     * Completes immediately for non-saturated sockets without entering poll() loops. */
    size_t fast_sent = 0;
    cwist_write_status_t fast_st =
        cwist_http_sendmsg_speculative(fd, iov, iovcnt, flags, &fast_sent);
    if (fast_st == CWIST_WRITE_DONE) {
        return 0;
    } else if (fast_st == CWIST_WRITE_ERR) {
        return -1;
    }

    struct iovec *cur = iov;
    int curcnt = iovcnt;

    /* Advance by bytes already sent in fast-path attempt */
    while (curcnt > 0 && fast_sent >= cur->iov_len) {
        fast_sent -= cur->iov_len;
        cur++;
        curcnt--;
    }
    if (curcnt > 0 && fast_sent > 0) {
        cur->iov_base = (char *)cur->iov_base + fast_sent;
        cur->iov_len -= fast_sent;
    }

    while (curcnt > 0) {
        if (cwist_http_now_ms() >= deadline_ms) return -1;
        struct msghdr msg = {0};
        msg.msg_iov = cur;
        msg.msg_iovlen = (size_t)curcnt;
        ssize_t n = sendmsg(fd, &msg, flags);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                int wait_ms = cwist_http_write_wait_ms(deadline_ms);
                if (wait_ms <= 0) return -1;
                struct pollfd pfd = {.fd = fd, .events = POLLOUT};
                int ret = poll(&pfd, 1, wait_ms);
                if (ret <= 0) return -1;
                if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return -1;
                continue;
            }
            return -1;
        }
        if (n == 0) return -1;

        while (curcnt > 0 && (size_t)n >= cur->iov_len) {
            n -= (ssize_t)cur->iov_len;
            cur++;
            curcnt--;
        }
        if (curcnt > 0) {
            cur->iov_base = (char *)cur->iov_base + n;
            cur->iov_len -= (size_t)n;
        }
    }
    return 0;
#else
    /* WASI preview1 has no sockets; sending is impossible. Callers treat
     * this as a write error and tear the connection down. */
    (void)fd;
    (void)iov;
    (void)iovcnt;
    (void)flags;
    return -1;
#endif
}

/**
 * @brief Attempt an optimized file-stream send path using platform sendfile support.
 * @param client_fd Connected client socket descriptor.
 * @param res Response object configured for file streaming.
 * @return true when the file body and headers were transmitted successfully.
 */
static bool cwist_http_stream_file_fast(int client_fd, cwist_http_response *res) {
    if (!res || !res->use_file_stream || res->file_stream_fd < 0) return false;
    const uint64_t deadline_ms = cwist_http_now_ms() + CWIST_HTTP_WRITE_TOTAL_TIMEOUT_MS;
    size_t remaining = res->file_stream_len;
    off_t offset = res->file_stream_offset;
#if defined(__linux__)
    const bool cork = cwist_tcp_cork_enabled();
    const size_t burst = cork ? cwist_tcp_cork_burst() : 0;
    size_t since_flush = 0;
#endif
    while (remaining > 0) {
        if (cwist_http_now_ms() >= deadline_ms) return false;
#if defined(__linux__)
        /* Cap each sendfile at the remaining burst budget so flushes land on
         * moderate boundaries instead of one giant clump. */
        size_t quota = remaining;
        if (cork && burst - since_flush < quota) quota = burst - since_flush;
        ssize_t sent = sendfile(client_fd, res->file_stream_fd, &offset, quota);
        if (sent < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                int wait_ms = cwist_http_write_wait_ms(deadline_ms);
                if (wait_ms <= 0) return false;
                struct pollfd pfd = {.fd = client_fd, .events = POLLOUT};
                int ret = poll(&pfd, 1, wait_ms);
                if (ret <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return false;
                continue;
            }
            return false;
        }
        if (sent == 0) break;
        remaining -= (size_t)sent;
        if (cork) {
            since_flush += (size_t)sent;
            if (since_flush >= burst && remaining > 0) {
                cwist_tcp_cork_flush(client_fd);
                since_flush = 0;
            }
        }
#else
        /* Portable read+write fallback for macOS, FreeBSD, and other platforms.
           lseek is used to handle the offset since pread avoids modifying the
           file descriptor's position across calls. */
        char buf[65536];
        size_t to_read = remaining < sizeof(buf) ? remaining : sizeof(buf);
        ssize_t n = pread(res->file_stream_fd, buf, to_read, offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) break;
        ssize_t nw = 0;
        while (nw < n) {
            if (cwist_http_now_ms() >= deadline_ms) return false;
            ssize_t w = write(client_fd, buf + nw, (size_t)(n - nw));
            if (w < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    int wait_ms = cwist_http_write_wait_ms(deadline_ms);
                    if (wait_ms <= 0) return false;
                    struct pollfd pfd = {.fd = client_fd, .events = POLLOUT};
                    int ret = poll(&pfd, 1, wait_ms);
                    if (ret <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return false;
                    continue;
                }
                return false;
            }
            nw += w;
        }
        offset += nw;
        remaining -= (size_t)nw;
#endif
    }
    res->file_stream_offset = offset;
    return remaining == 0;
}

static int cwist_http_send_all(int fd, const void *buf, size_t len, int flags) {
#if !defined(CWIST_PLATFORM_NO_SOCKETS)
    const uint64_t deadline_ms = cwist_http_now_ms() + CWIST_HTTP_WRITE_TOTAL_TIMEOUT_MS;
    const char *p = (const char *)buf;
    size_t sent = 0;
    while (sent < len) {
        if (cwist_http_now_ms() >= deadline_ms) return -1;
        ssize_t n = send(fd, p + sent, len - sent, flags);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                int wait_ms = cwist_http_write_wait_ms(deadline_ms);
                if (wait_ms <= 0) return -1;
                struct pollfd pfd = {.fd = fd, .events = POLLOUT};
                int ret = poll(&pfd, 1, wait_ms);
                if (ret <= 0) return -1;
                if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return -1;
                continue;
            }
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
    }
    return 0;
#else
    (void)fd;
    (void)buf;
    (void)len;
    (void)flags;
    return -1;
#endif
}

/**
 * @brief Serialize and send an HTTP response to a connected client socket.
 * @param client_fd Connected client socket descriptor.
 * @param res Response object to send.
 * @return Tagged CWIST error describing success or transmission failure.
 */
cwist_error_t cwist_http_send_response(int client_fd, cwist_http_response *res) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);

    if (client_fd < 0 || !res) {
        err.error.err_i16 = -1;
        return err;
    }
    cwist_http_response_stream_finalize(res);

    // 1. Prepare Headers (on the stack; a larger block goes to the heap, #1585)
    char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
    char *header_heap = NULL;
    size_t header_len =
        cwist_http_serialize_headers_alloc(res, header_buf, sizeof(header_buf), &header_heap);
    if (header_len == 0) {
        cwist_http_response_release_ptr_body(res);
        cwist_http_response_release_file_stream(res);
        err.error.err_i16 = -1;
        return err;
    }

    const bool bodyless = CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code);
    const void *body_ptr = NULL;
    size_t body_len = 0;

    if (!bodyless) {
        cwist_http_response_body_view(res, &body_ptr, &body_len);
    }

    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif

#if defined(__linux__) && defined(TCP_CORK)
    const bool cork = cwist_tcp_cork_enabled();
    if (cork) {
        cwist_tcp_cork_set(client_fd, true);
#if defined(MSG_MORE)
        /* File body follows: let the headers merge with the first burst. */
        if (!bodyless && res->use_file_stream) flags |= MSG_MORE;
#endif
    }
#endif

    if (!header_heap && !bodyless && !res->use_file_stream && body_len > 0 && body_ptr &&
        body_len <= sizeof(header_buf) - header_len) {
        memcpy(header_buf + header_len, body_ptr, body_len);
        err.error.err_i16 =
            (cwist_http_send_all(client_fd, header_buf, header_len + body_len, flags) == 0) ? 0
                                                                                             : -1;
    } else {
        // 3. sendmsg (Scatter/Gather + Flags) - Zero Copy Send
        struct iovec iov[2];
        int iov_cnt = 1;

        iov[0].iov_base = header_heap ? header_heap : header_buf;
        iov[0].iov_len = header_len;

        if (!bodyless && !res->use_file_stream && body_len > 0 && body_ptr) {
            iov[1].iov_base = (void *)body_ptr;
            iov[1].iov_len = body_len;
            iov_cnt = 2;
        }

        if (cwist_http_sendmsg_all(client_fd, iov, iov_cnt, flags) != 0) {
            err.error.err_i16 = -1;
        } else {
            err.error.err_i16 = 0;
            if (!bodyless && res->use_file_stream) {
                if (!cwist_http_stream_file_fast(client_fd, res)) {
                    err.error.err_i16 = -1;
                }
            }
        }
    }

#if defined(__linux__) && defined(TCP_CORK)
    /* Uncorking flushes the final partial burst; runs on every outcome so a
     * failed send can never leave the socket corked. */
    if (cork) cwist_tcp_cork_set(client_fd, false);
#endif

    cwist_free(header_heap);
    cwist_http_response_release_ptr_body(res);
    cwist_http_response_release_file_stream(res);
    return err;
}

/**
 * @brief Send only the status line and headers of a response (RFC 9110 section 9.3.2
 * HEAD semantics): Content-Length reflects the would-be body, but no body
 * bytes are written. Body resources are released as in the full send path.
 */
cwist_error_t cwist_http_send_response_head(int client_fd, cwist_http_response *res) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (client_fd < 0 || !res) {
        err.error.err_i16 = -1;
        return err;
    }

    char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
    char *header_heap = NULL;
    size_t header_len =
        cwist_http_serialize_headers_alloc(res, header_buf, sizeof(header_buf), &header_heap);
    if (header_len == 0) {
        cwist_http_response_release_ptr_body(res);
        cwist_http_response_release_file_stream(res);
        err.error.err_i16 = -1;
        return err;
    }

    struct iovec iov = {.iov_base = header_heap ? header_heap : header_buf, .iov_len = header_len};
    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif

    err.error.err_i16 = (cwist_http_sendmsg_all(client_fd, &iov, 1, flags) == 0) ? 0 : -1;

    cwist_free(header_heap);
    cwist_http_response_release_ptr_body(res);
    cwist_http_response_release_file_stream(res);
    return err;
}

int cwist_http_write_raw(int client_fd, const void *buf, size_t len) {
    if (client_fd < 0) return -1;
    if (len == 0) return 0;
    if (!buf) return -1;
    struct iovec iov = {.iov_base = (void *)buf, .iov_len = len};
    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif
    return cwist_http_sendmsg_all(client_fd, &iov, 1, flags);
}

int cwist_http_write_chunk(int client_fd, const void *buf, size_t len) {
    if (client_fd < 0) return -1;
    if (len == 0) return 0;
    if (!buf) return -1;
    char hdr[24];
    size_t hlen = http_format_chunk_hdr(len, hdr);
    struct iovec iov[3] = {
        {.iov_base = hdr, .iov_len = hlen},
        {.iov_base = (void *)buf, .iov_len = len},
        {.iov_base = (void *)"\r\n", .iov_len = 2},
    };
    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif
    return cwist_http_sendmsg_all(client_fd, iov, 3, flags);
}

void cwist_http_async_finish_stream(int client_fd, cwist_reactor_t *reactor,
                                    cwist_http_async_conn_t *conn, bool keep_alive) {
    if (keep_alive && atomic_load(&g_cwist_running)) {
        cwist_http_async_rearm(client_fd, reactor, conn);
    } else {
        cwist_http_priv_async_close(client_fd, conn);
    }
}

static cwist_error_t http_async_send_response(cwist_http_async_conn_t *conn, int client_fd,
                                              cwist_http_response *res) {
#ifndef CWIST_PLATFORM_NO_PROC
    if (conn->https_conn) {
        return cwist_https_send_response((cwist_https_connection *)conn->https_conn, res);
    }
#endif
    return cwist_http_send_response(client_fd, res);
}

int cwist_http_priv_async_write_raw(cwist_http_async_conn_t *conn, int client_fd, const void *data,
                                size_t len) {
#ifndef CWIST_PLATFORM_NO_PROC
    if (conn->https_conn) {
        return cwist_https_write_raw((cwist_https_connection *)conn->https_conn, data, len);
    }
#endif
    struct iovec iov = {.iov_base = (void *)data, .iov_len = len};
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
#ifdef MSG_DONTWAIT
    flags |= MSG_DONTWAIT;
#endif
    return cwist_http_sendmsg_all(client_fd, &iov, 1, flags);
}

static void http_async_prepare_response(cwist_http_async_conn_t *conn, cwist_http_response *res) {
    cwist_https_connection *https = (cwist_https_connection *)conn->https_conn;
    if (!https || !https->http3_enabled || cwist_http_header_get(res->headers, "Alt-Svc")) return;
    struct sockaddr_storage ss;
    socklen_t ss_len = sizeof(ss);
    int port = 443;
    if (getsockname(conn->fd, (struct sockaddr *)&ss, &ss_len) == 0) {
        if (ss.ss_family == AF_INET)
            port = ntohs(((struct sockaddr_in *)&ss)->sin_port);
        else if (ss.ss_family == AF_INET6)
            port = ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
    }
    char alt_svc[64];
    snprintf(alt_svc, sizeof(alt_svc), "h3=\":%d\"; ma=86400", port);
    cwist_error_t err = cwist_http_header_add(&res->headers, "Alt-Svc", alt_svc);
    if (!cwist_error_is_ok(&err)) res->status_code = CWIST_HTTP_INTERNAL_ERROR;
    cwist_error_dispose(&err);
}

cwist_write_status_t cwist_http_priv_async_write_speculative(cwist_http_async_conn_t *conn,
                                                         struct iovec *iov, int iov_cnt, int flags,
                                                         size_t *sent) {
    if (!conn->https_conn) {
        return cwist_http_sendmsg_speculative(conn->fd, iov, iov_cnt, flags, sent);
    }

#ifndef CWIST_PLATFORM_NO_PROC
    cwist_https_connection *https = (cwist_https_connection *)conn->https_conn;
    if (!https->ssl) return CWIST_WRITE_ERR;
    if (iov_cnt > 1) {
        size_t total = 0;
        bool fits = true;
        for (int i = 0; i < iov_cnt; i++) {
            if (iov[i].iov_len > 16384 - total) {
                fits = false;
                break;
            }
            total += iov[i].iov_len;
        }
        if (fits) {
            char compact[16384];
            size_t off = 0;
            for (int i = 0; i < iov_cnt; i++) {
                memcpy(compact + off, iov[i].iov_base, iov[i].iov_len);
                off += iov[i].iov_len;
            }
            struct iovec one = {.iov_base = compact, .iov_len = total};
            return cwist_http_priv_async_write_speculative(conn, &one, 1, flags, sent);
        }
    }
    *sent = 0;
    for (int i = 0; i < iov_cnt; i++) {
        size_t off = 0;
        while (off < iov[i].iov_len) {
            size_t left = iov[i].iov_len - off;
            int chunk = left > 16384 ? 16384 : (int)left;
            ERR_clear_error();
            int n = SSL_write(https->ssl, (const char *)iov[i].iov_base + off, chunk);
            if (n > 0) {
                off += (size_t)n;
                *sent += (size_t)n;
                conn->tls_wait = 0;
                continue;
            }
            int ssl_err = SSL_get_error(https->ssl, n);
            if (ssl_err == SSL_ERROR_WANT_READ || ssl_err == SSL_ERROR_WANT_WRITE) {
                conn->tls_wait = ssl_err == SSL_ERROR_WANT_WRITE ? 1 : 0;
                return CWIST_WRITE_PENDING;
            }
            return CWIST_WRITE_ERR;
        }
    }
    return CWIST_WRITE_DONE;
#else
    return CWIST_WRITE_ERR;
#endif
}

/* --- Parked (POLLOUT-resumable) deferred-response writer --------------------
 * A deferred completion on the reactor path must never block the reactor
 * thread in the poll(POLLOUT) fallback of cwist_http_sendmsg_all.  When the
 * speculative sendmsg cannot drain the whole response, the unsent remainder
 * is deep-copied into an owned buffer (req/res/the arena are freed right
 * after the handoff) and parked on a one-shot write-readiness slot; each
 * POLLOUT event resumes the send, and the final event re-arms keep-alive or
 * closes exactly like the synchronous completion.  The slot payload carries
 * everything the callback needs, so no extra heap struct is required. */

typedef struct {
    int file_fd; /* sendfile source (Linux file mode). */
    off_t file_off;
    size_t file_left;
    bool close_file_fd; /* file_fd is our dup() and must be closed. */
    const char *body; /* Referenced pointer body (BODYREF mode). */
    size_t body_off;
    size_t body_left;
    cwist_http_body_cleanup_fn body_cleanup; /* Runs once at park finish. */
    void *body_cleanup_ctx;
    char *next_buf;   /* Staged bytes sent strictly after w->buf finishes (TLS retry invariant). */
    size_t next_off;
    size_t next_len;
} http_parked_write_state_t;

enum {
    HTTP_PARK_INLINE = 0, /* w.buf holds the full unsent remainder. */
    HTTP_PARK_FILE, /* w.buf holds unsent headers; state->file streams. */
    HTTP_PARK_BODYREF, /* w.buf holds unsent headers; state->body references. */
};

typedef struct {
    cwist_reactor_t *reactor;
    cwist_http_async_conn_t *conn;
    char *buf; /* Owned copy of the unsent header bytes (all modes). */
    size_t off;
    size_t len;
    http_parked_write_state_t *state; /* Heap state for FILE/BODYREF modes. */
    uint32_t deadline_sec; /* Absolute write deadline (monotonic sec). */
    uint8_t mode;
    bool keep_alive;
} http_parked_write_t;

_Static_assert(sizeof(http_parked_write_t) <= CWIST_REACTOR_PAYLOAD_SIZE,
               "parked write state must fit a reactor slot payload");

/**
 * @brief Absolute write deadline (monotonic seconds) for a parked write.
 */
static uint32_t http_parked_write_deadline(void) {
    return cwist_fast_monotonic_sec() + cwist_http_priv_keep_alive_timeout_sec();
}

static void http_parked_write_cb(int fd, void *ctx);

/* Re-park on a fresh one-shot POLLOUT slot; the slot copies the payload and
 * ownership of buf/state moves with it. False means the caller must finish. */
/**
 * @brief Re-park a deferred write on a fresh one-shot POLLOUT slot.
 * @return false past the deadline or when the slot could not be armed; the
 *         caller must finish the write path itself.
 */
static bool http_parked_rearm(int fd, http_parked_write_t *w) {
    if (!w || !w->reactor || !w->conn) return false;
    if (cwist_fast_monotonic_sec() > w->deadline_sec) return false;
    if (cwist_full_gc_enabled()) {
        if (w->buf) cwist_gc_scope_disown(w->buf);
        if (w->state) {
            if (w->state->next_buf) cwist_gc_scope_disown(w->state->next_buf);
            cwist_gc_scope_disown(w->state);
        }
    }
    /* Idle-sweep ownership while parked (#1521): reap_waiting marks the armed
     * POLLOUT slot so cwist_http_priv_reap_sweep_cb may kick it, and the first park
     * stamps last_active. Progress refreshes last_active where the write
     * deadline is refreshed, so a reader that stops draining gets the same
     * deadline a firing POLLOUT would have enforced -- the sweep's shutdown()
     * makes POLLOUT fire, and the callback finishes with drained=false. */
    if (!__atomic_load_n(&w->conn->reap_waiting, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&w->conn->reap_waiting, true, __ATOMIC_RELEASE);
        __atomic_store_n(&w->conn->last_active_sec, cwist_fast_monotonic_sec(), __ATOMIC_RELEASE);
    }
    if (w->conn->https_conn && !w->conn->tls_wait) {
        return cwist_reactor_add(w->reactor, fd, http_parked_write_cb, w, sizeof(*w));
    }
    return cwist_reactor_add_out(w->reactor, fd, http_parked_write_cb, w, sizeof(*w));
}

/**
 * @brief Finish a parked write: release buffers and re-arm or close.
 *
 * Re-arms keep-alive only when the body drained fully and the app is still
 * running; otherwise closes the connection.
 */
static void http_parked_write_finish(int fd, http_parked_write_t *w, bool drained) {
    cwist_reactor_t *reactor = w->reactor;
    cwist_http_async_conn_t *conn = w->conn;
    if (conn) __atomic_store_n(&conn->reap_waiting, false, __ATOMIC_RELEASE);
    bool keep = w->keep_alive && drained && atomic_load(&g_cwist_running);
    cwist_free(w->buf);
    if (w->state) {
#if defined(__linux__)
        if (w->state->close_file_fd && w->state->file_fd >= 0) close(w->state->file_fd);
#endif
        if (w->state->body_cleanup && w->state->body) {
            size_t total = w->state->body_off + w->state->body_left;
            w->state->body_cleanup((void *)w->state->body, total, w->state->body_cleanup_ctx);
        }
        cwist_free(w->state->next_buf);
        cwist_free(w->state);
    }
    if (keep) {
        cwist_http_async_rearm(fd, reactor, conn);
    } else {
        cwist_http_priv_async_close(fd, conn);
    }
}

/**
 * @brief POLLOUT callback draining a parked (deferred) response write.
 *
 * Sends the buffered remainder, the sendfile body (FILE mode), or the
 * referenced pointer body (BODYREF mode); re-parks on EAGAIN until the
 * deadline. Frees the park state and re-arms or closes via
 * http_parked_write_finish().
 */
static int http_parked_drain(http_parked_write_t *w, const char *buf, size_t *off, size_t *left) {
    struct iovec iov = {.iov_base = (void *)(buf + *off), .iov_len = *left};
    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif
    size_t sent = 0;
    cwist_write_status_t st = cwist_http_priv_async_write_speculative(w->conn, &iov, 1, flags, &sent);
    *off += sent;
    *left -= sent;
    if (sent > 0) {
        w->deadline_sec = http_parked_write_deadline();
        /* #1521: the sweep's idle clock must track parked progress too. */
        __atomic_store_n(&w->conn->last_active_sec, cwist_fast_monotonic_sec(), __ATOMIC_RELEASE);
    }
    if (st == CWIST_WRITE_PENDING) return http_parked_rearm(w->conn->fd, w) ? 0 : -1;
    return st == CWIST_WRITE_DONE ? 1 : -1;
}

static void http_parked_write_cb(int fd, void *ctx) {
    http_parked_write_t *w = (http_parked_write_t *)ctx;
    (void)fd;

    for (;;) {
        while (w->off < w->len) {
            size_t left = w->len - w->off;
            int rc = http_parked_drain(w, w->buf, &w->off, &left);
            if (rc == 0) return;
            if (rc < 0) {
                http_parked_write_finish(fd, w, false);
                return;
            }
        }
        cwist_free(w->buf);
        w->buf = NULL;
        w->off = 0;
        w->len = 0;
        if (w->state && w->state->next_buf && w->state->next_off < w->state->next_len) {
            w->buf = w->state->next_buf;
            w->off = w->state->next_off;
            w->len = w->state->next_len;
            w->state->next_buf = NULL;
            w->state->next_off = 0;
            w->state->next_len = 0;
            continue;
        }
        break;
    }

    if (w->mode == HTTP_PARK_FILE) {
#if defined(__linux__)
        http_parked_write_state_t *f = w->state;
        while (f && f->file_left > 0) {
            if (w->conn->https_conn) {
                char file_buf[16384];
                size_t want = f->file_left < sizeof(file_buf) ? f->file_left : sizeof(file_buf);
                ssize_t n = pread(f->file_fd, file_buf, want, f->file_off);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
                w->buf = cwist_alloc((size_t)n);
                if (!w->buf) break;
                memcpy(w->buf, file_buf, (size_t)n);
                w->off = 0;
                w->len = (size_t)n;
                f->file_off += n;
                f->file_left -= (size_t)n;
                size_t left = (size_t)n;
                int rc = http_parked_drain(w, w->buf, &w->off, &left);
                if (rc == 0) return;
                cwist_free(w->buf);
                w->buf = NULL;
                if (rc < 0) break;
                continue;
            }
            ssize_t n = sendfile(fd, f->file_fd, &f->file_off, f->file_left);
            if (n > 0) {
                f->file_left -= (size_t)n;
                w->deadline_sec = http_parked_write_deadline();
                __atomic_store_n(&w->conn->last_active_sec, cwist_fast_monotonic_sec(),
                                 __ATOMIC_RELEASE);
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && http_parked_rearm(fd, w)) {
                return;
            }
            break;
        }
        http_parked_write_finish(fd, w, f && f->file_left == 0);
#else
        http_parked_write_finish(fd, w, false);
#endif
        return;
    }

    if (w->mode == HTTP_PARK_BODYREF) {
        http_parked_write_state_t *s = w->state;
        while (s && s->body_left > 0) {
            int rc = http_parked_drain(w, s->body, &s->body_off, &s->body_left);
            if (rc == 0) return;
            if (rc < 0) break;
        }
        http_parked_write_finish(fd, w, s && s->body_left == 0);
        return;
    }

    http_parked_write_finish(fd, w, true);
}

/**
 * @brief Park a response whose body must not be deep-copied: a file stream
 * (FILE mode; body not resident in memory) or a pointer body (BODYREF mode;
 * often multi-MiB). The unsent header remainder is copied into the payload
 * and the body streams from heap state on resume.
 *
 * On success, BODYREF mode transfers pointer-body ownership (including the
 * cleanup hook) to the park state; the caller's release calls become no-ops.
 * On failure nothing is parked and body ownership stays with the caller so
 * fallback deep-copy paths can still read and release the body once (#1927).
 *
 * @return true when parked (conn handed to the reactor slot), false when
 *         nothing was parked and the caller must finish another way.
 */
static bool http_park_streamed_body(int client_fd, cwist_reactor_t *reactor,
                                    cwist_http_async_conn_t *conn, cwist_http_response *res,
                                    const char *header_buf, size_t header_len, size_t header_sent,
                                    const void *body_ptr, size_t body_len, bool keep_alive,
                                    bool file_mode) {
    http_parked_write_state_t *st = cwist_alloc(sizeof(*st));
    if (!st) return false;
    memset(st, 0, sizeof(*st));
    if (file_mode) {
#if defined(__linux__)
        st->file_fd = res->file_stream_fd;
        st->file_off = res->file_stream_offset;
        st->file_left = res->file_stream_len;
        if (res->file_stream_auto_close) {
            int dupfd = dup(res->file_stream_fd);
            if (dupfd < 0) {
                cwist_free(st);
                return false;
            }
            st->file_fd = dupfd;
            st->close_file_fd = true;
        }
#else
        cwist_free(st);
        return false;
#endif
    } else {
        size_t body_sent = header_sent > header_len ? header_sent - header_len : 0;
        if (body_sent > body_len) body_sent = body_len;
        st->body = (const char *)body_ptr;
        st->body_off = body_sent;
        st->body_left = body_len - body_sent;
        st->body_cleanup = res->ptr_body_cleanup;
        st->body_cleanup_ctx = res->ptr_body_cleanup_ctx;
    }

    http_parked_write_t w = {
        .reactor = reactor,
        .conn = conn,
        .buf = NULL,
        .off = 0,
        .len = 0,
        .state = st,
        .deadline_sec = http_parked_write_deadline(),
        .mode = file_mode ? HTTP_PARK_FILE : HTTP_PARK_BODYREF,
        .keep_alive = keep_alive,
    };
    size_t hd_left = header_sent < header_len ? header_len - header_sent : 0;
    if (hd_left > 0) {
        w.buf = cwist_alloc(hd_left);
        if (!w.buf) goto fail;
        memcpy(w.buf, header_buf + header_sent, hd_left);
        w.len = hd_left;
    }
    if (http_parked_rearm(client_fd, &w)) {
        if (!file_mode) {
            /* Ownership of the pointer body (and its cleanup hook) moved to the
             * park state; the caller's release becomes a no-op. */
            res->is_ptr_body = false;
            res->ptr_body = NULL;
            res->ptr_body_len = 0;
            res->ptr_body_cleanup = NULL;
            res->ptr_body_cleanup_ctx = NULL;
        }
        return true;
    }

fail:
    cwist_free(w.buf);
#if defined(__linux__)
    if (st->close_file_fd && st->file_fd >= 0) close(st->file_fd);
#endif
    cwist_free(st);
    return false;
}

typedef enum {
    CWIST_FILE_BEGIN_FALLBACK = 0, /* nothing sent; caller may use the legacy path */
    CWIST_FILE_BEGIN_HANDLED, /* finished, parked, or closed; conn handled */
} cwist_file_begin_result_t;

/**
 * @brief Begin an async file-stream response without blocking a reactor
 * thread: headers via the speculative fast path, the body through a
 * non-blocking sendfile burst, and any EAGAIN parks the remaining
 * {fd, offset} state on a one-shot POLLOUT slot.
 * @param defer When false, completion rearms/closes the connection inline;
 *              when true, the outcome is reported through status_out for the
 *              caller to handle.
 * @return CWIST_FILE_BEGIN_HANDLED when the response is fully handled here
 *         (finished, parked, or the connection closed);
 *         CWIST_FILE_BEGIN_FALLBACK when nothing was sent and the caller may
 *         still use the legacy bounded-blocking path.
 */
static cwist_file_begin_result_t cwist_http_file_begin(int client_fd, cwist_http_response *res,
                                                       cwist_reactor_t *reactor,
                                                       cwist_http_async_conn_t *conn,
                                                       bool keep_alive, bool defer,
                                                       cwist_async_send_status_t *status_out) {
#if !defined(__linux__)
    /* The non-blocking burst below relies on Linux sendfile(2) and dup(2).
     * Elsewhere (macOS/BSD sendfile has a different signature; Emscripten and
     * WASI have neither) nothing has been sent yet, so let the caller use the
     * bounded-blocking path, like http_park_streamed_body() does. */
    (void)client_fd;
    (void)res;
    (void)reactor;
    (void)conn;
    (void)keep_alive;
    (void)defer;
    (void)status_out;
    return CWIST_FILE_BEGIN_FALLBACK;
#else
    char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
    char *header_heap = NULL;
    size_t header_len =
        cwist_http_serialize_headers_alloc(res, header_buf, sizeof(header_buf), &header_heap);
    if (header_len == 0) {
        cwist_free(header_heap);
        return CWIST_FILE_BEGIN_FALLBACK;
    }
    const char *hdr_ptr = header_heap ? header_heap : header_buf;
    keep_alive = keep_alive && res->keep_alive;

    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif

    struct iovec iov = {.iov_base = (void *)hdr_ptr, .iov_len = header_len};
    size_t sent = 0;
    cwist_write_status_t hst = cwist_http_priv_async_write_speculative(conn, &iov, 1, flags, &sent);

    if (!res->use_file_stream) {
        /* Header overflow stripped the file stream and emitted a bare 500 (#1927). */
        if (hst == CWIST_WRITE_PENDING) {
            size_t left = header_len - sent;
            http_parked_write_t w = {
                .reactor = reactor,
                .conn = conn,
                .buf = cwist_alloc(left),
                .off = 0,
                .len = left,
                .deadline_sec = http_parked_write_deadline(),
                .keep_alive = false,
            };
            if (w.buf) {
                memcpy(w.buf, hdr_ptr + sent, left);
                if (http_parked_rearm(client_fd, &w)) {
                    cwist_free(header_heap);
                    if (defer && status_out) *status_out = CWIST_ASYNC_SEND_DEFERRED;
                    return CWIST_FILE_BEGIN_HANDLED;
                }
                cwist_free(w.buf);
            }
        }
        cwist_free(header_heap);
        if (defer) {
            if (status_out) *status_out = CWIST_ASYNC_SEND_CLOSE;
        } else {
            cwist_http_priv_async_close(client_fd, conn);
        }
        return CWIST_FILE_BEGIN_HANDLED;
    }

    if (hst == CWIST_WRITE_PENDING) {
        if (http_park_streamed_body(client_fd, reactor, conn, res, hdr_ptr, header_len, sent, NULL,
                                    0, keep_alive, true)) {
            cwist_free(header_heap);
            cwist_http_response_release_file_stream(res);
            if (defer && status_out) *status_out = CWIST_ASYNC_SEND_DEFERRED;
            return CWIST_FILE_BEGIN_HANDLED;
        }
        cwist_free(header_heap);
        if (sent > 0) {
            /* Partial headers already went out on the wire; falling back to
             * resend headers from byte 0 would corrupt the response stream. */
            cwist_http_response_release_file_stream(res);
            if (defer) {
                if (status_out) *status_out = CWIST_ASYNC_SEND_CLOSE;
            } else {
                cwist_http_priv_async_close(client_fd, conn);
            }
            return CWIST_FILE_BEGIN_HANDLED;
        }
        return CWIST_FILE_BEGIN_FALLBACK;
    }
    cwist_free(header_heap);

    /* Headers are on the wire (or failed fatally): from here the legacy path
     * would resend them, so this function owns the outcome. */
    if (hst == CWIST_WRITE_ERR) {
        cwist_http_response_release_file_stream(res);
        if (defer) {
            if (status_out) *status_out = CWIST_ASYNC_SEND_CLOSE;
        } else {
            cwist_http_priv_async_close(client_fd, conn);
        }
        return CWIST_FILE_BEGIN_HANDLED;
    }

    if (res->file_stream_len == 0) {
        cwist_http_response_release_file_stream(res);
        if (keep_alive && atomic_load(&g_cwist_running)) {
            if (defer && status_out) {
                *status_out = CWIST_ASYNC_SEND_KEEPALIVE;
            } else {
                cwist_http_async_rearm(client_fd, reactor, conn);
            }
        } else {
            if (defer && status_out) {
                *status_out = CWIST_ASYNC_SEND_CLOSE;
            } else {
                cwist_http_priv_async_close(client_fd, conn);
            }
        }
        return CWIST_FILE_BEGIN_HANDLED;
    }

    http_parked_write_state_t *st = cwist_alloc(sizeof(*st));
    if (!st) {
        cwist_http_response_release_file_stream(res);
        if (defer) {
            if (status_out) *status_out = CWIST_ASYNC_SEND_CLOSE;
        } else {
            cwist_http_priv_async_close(client_fd, conn);
        }
        return CWIST_FILE_BEGIN_HANDLED;
    }
    memset(st, 0, sizeof(*st));
    st->file_fd = res->file_stream_fd;
    st->file_off = res->file_stream_offset;
    st->file_left = res->file_stream_len;
    if (res->file_stream_auto_close) {
        int dupfd = dup(res->file_stream_fd);
        if (dupfd < 0) {
            cwist_free(st);
            cwist_http_response_release_file_stream(res);
            if (defer) {
                if (status_out) *status_out = CWIST_ASYNC_SEND_CLOSE;
            } else {
                cwist_http_priv_async_close(client_fd, conn);
            }
            return CWIST_FILE_BEGIN_HANDLED;
        }
        st->file_fd = dupfd;
        st->close_file_fd = true;
    }
    cwist_http_response_release_file_stream(res);

    if (conn->https_conn) {
        http_parked_write_t w = {
            .reactor = reactor,
            .conn = conn,
            .state = st,
            .deadline_sec = http_parked_write_deadline(),
            .mode = HTTP_PARK_FILE,
            .keep_alive = keep_alive,
        };
        if (defer) {
            /* SSL_write of the headers cleared conn->tls_wait to 0; set it to 1
             * so http_parked_rearm() registers POLLOUT instead of POLLIN (#1911). */
            conn->tls_wait = 1;
            if (http_parked_rearm(client_fd, &w)) {
                if (status_out) *status_out = CWIST_ASYNC_SEND_DEFERRED;
            } else {
                conn->tls_wait = 0;
                if (st->close_file_fd && st->file_fd >= 0) close(st->file_fd);
                cwist_free(st);
                if (status_out) *status_out = CWIST_ASYNC_SEND_CLOSE;
            }
        } else {
            http_parked_write_cb(client_fd, &w);
        }
        return CWIST_FILE_BEGIN_HANDLED;
    }

    while (st->file_left > 0) {
        ssize_t n = sendfile(client_fd, st->file_fd, &st->file_off, st->file_left);
        if (n > 0) {
            st->file_left -= (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            http_parked_write_t w = {
                .reactor = reactor,
                .conn = conn,
                .buf = NULL,
                .off = 0,
                .len = 0,
                .state = st,
                .deadline_sec = http_parked_write_deadline(),
                .mode = HTTP_PARK_FILE,
                .keep_alive = keep_alive,
            };
            if (http_parked_rearm(client_fd, &w)) {
                if (defer && status_out) *status_out = CWIST_ASYNC_SEND_DEFERRED;
                return CWIST_FILE_BEGIN_HANDLED;
            }
            break;
        }
        break;
    }

    bool drained = st->file_left == 0;
    if (st->close_file_fd) close(st->file_fd);
    cwist_free(st);
    if (drained && keep_alive && atomic_load(&g_cwist_running)) {
        if (defer && status_out) {
            *status_out = CWIST_ASYNC_SEND_KEEPALIVE;
        } else {
            cwist_http_async_rearm(client_fd, reactor, conn);
        }
    } else {
        if (defer && status_out) {
            *status_out = CWIST_ASYNC_SEND_CLOSE;
        } else {
            cwist_http_priv_async_close(client_fd, conn);
        }
    }
    return CWIST_FILE_BEGIN_HANDLED;
#endif
}

/**
 * @brief Send a response on the async path, parking the unsent remainder on
 * EAGAIN instead of blocking the reactor thread.
 *
 * Pointer bodies park by reference (ownership moves to the park state);
 * other bodies deep-copy the unsent remainder. File streams use the
 * non-blocking sendfile path. On completion the connection is re-armed for
 * keep-alive or closed.
 */
void cwist_http_async_send_response(int client_fd, cwist_http_response *res,
                                    cwist_reactor_t *reactor, cwist_http_async_conn_t *conn,
                                    bool keep_alive, bool head_only) {
    if (client_fd < 0 || !res || !reactor || !conn) {
        cwist_http_priv_async_close(client_fd, conn);
        return;
    }
    http_async_prepare_response(conn, res);
    if (!cwist_http_response_stream_finalize(res)) keep_alive = false;

    /* File streams: headers via the speculative path, body via non-blocking
     * sendfile; EAGAIN parks {fd, offset} state instead of blocking a
     * reactor thread in poll(). Falls back to the bounded-blocking path
     * only when nothing has been sent yet. */
    if (!head_only && !CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code) && res->use_file_stream) {
#if defined(__linux__)
        if (cwist_http_file_begin(client_fd, res, reactor, conn, keep_alive, false, NULL) ==
            CWIST_FILE_BEGIN_HANDLED) {
            return;
        }
#endif
        cwist_error_t err = http_async_send_response(conn, client_fd, res);
        if (keep_alive && err.error.err_i16 == 0) {
            cwist_http_async_rearm(client_fd, reactor, conn);
        } else {
            cwist_http_priv_async_close(client_fd, conn);
        }
        return;
    }

    char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
    char *header_heap = NULL;
    size_t header_len =
        cwist_http_serialize_headers_alloc(res, header_buf, sizeof(header_buf), &header_heap);
    if (header_len == 0) {
        cwist_free(header_heap);
        cwist_http_response_release_ptr_body(res);
        cwist_http_response_release_file_stream(res);
        cwist_http_priv_async_close(client_fd, conn);
        return;
    }
    const char *hdr_ptr = header_heap ? header_heap : header_buf;
    keep_alive = keep_alive && res->keep_alive;

    const void *body_ptr = NULL;
    size_t body_len = 0;
    if (!head_only && !CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code)) {
        cwist_http_response_body_view(res, &body_ptr, &body_len);
    }

    struct iovec iov[2];
    int iov_cnt = 1;
    iov[0].iov_base = (void *)hdr_ptr;
    iov[0].iov_len = header_len;
    if (body_len > 0 && body_ptr) {
        iov[1].iov_base = (void *)body_ptr;
        iov[1].iov_len = body_len;
        iov_cnt = 2;
    }

    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif

    size_t sent = 0;
    cwist_write_status_t st = cwist_http_priv_async_write_speculative(conn, iov, iov_cnt, flags, &sent);

    if (st == CWIST_WRITE_PENDING) {
        /* A pointer body parks by reference: ownership (and the cleanup
         * hook) moves to the park state instead of deep-copying the body.
         * Guard against BoringSSL SSL_R_BAD_WRITE_RETRY when speculative write
         * compacted header+body (<= 16 KiB) into one SSL_write (#1927). */
        bool tls_compacted_pending = conn->https_conn != NULL && (header_len + body_len) <= 16384;
        if (!tls_compacted_pending && res->is_ptr_body && body_ptr && body_len > 0 &&
            http_park_streamed_body(client_fd, reactor, conn, res, hdr_ptr, header_len, sent,
                                    body_ptr, body_len, keep_alive, false)) {
            cwist_free(header_heap);
            cwist_http_response_release_ptr_body(res); /* no-op: ownership moved */
            cwist_http_response_release_file_stream(res);
            return;
        }
        /* Deep-copy the unsent remainder before releasing the body: the
         * completion frees req/res (and the arena) right after we return. */
        size_t total = header_len + body_len;
        size_t left = total - sent;
        http_parked_write_t w = {
            .reactor = reactor,
            .conn = conn,
            .buf = cwist_alloc(left),
            .off = 0,
            .len = left,
            .deadline_sec = http_parked_write_deadline(),
            .keep_alive = keep_alive,
        };
        if (w.buf) {
            size_t hd_off = sent < header_len ? sent : header_len;
            size_t hd_left = header_len - hd_off;
            memcpy(w.buf, hdr_ptr + hd_off, hd_left);
            if (left > hd_left) {
                size_t body_off = sent > header_len ? sent - header_len : 0;
                memcpy(w.buf + hd_left, (const char *)body_ptr + body_off, left - hd_left);
            }
        }
        cwist_free(header_heap);
        cwist_http_response_release_ptr_body(res);
        cwist_http_response_release_file_stream(res);
        if (w.buf && http_parked_rearm(client_fd, &w)) {
            return;
        }
        cwist_free(w.buf);
        cwist_http_priv_async_close(client_fd, conn);
        return;
    }

    cwist_free(header_heap);
    cwist_http_response_release_ptr_body(res);
    cwist_http_response_release_file_stream(res);
    if (st == CWIST_WRITE_DONE && keep_alive && atomic_load(&g_cwist_running)) {
        cwist_http_async_rearm(client_fd, reactor, conn);
    } else {
        cwist_http_priv_async_close(client_fd, conn);
    }
}

/**
 * @brief Async send variant that reports the outcome to the caller instead of
 * re-arming or closing the connection itself (deferred-completion handoff).
 * @return KEEPALIVE / DEFERRED / CLOSE describing the connection's fate.
 */
cwist_async_send_status_t cwist_http_send_response_async(int client_fd, cwist_http_response *res,
                                                         cwist_http_async_conn_t *conn,
                                                         bool keep_alive, bool head_only) {
    if (client_fd < 0 || !res || !conn) return CWIST_ASYNC_SEND_CLOSE;
    http_async_prepare_response(conn, res);
    if (!cwist_http_response_stream_finalize(res)) keep_alive = false;

    if (!head_only && !CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code) && res->use_file_stream) {
#if defined(__linux__)
        cwist_async_send_status_t fstatus = CWIST_ASYNC_SEND_CLOSE;
        if (cwist_http_file_begin(client_fd, res, conn->reactor, conn, keep_alive, true,
                                  &fstatus) == CWIST_FILE_BEGIN_HANDLED) {
            return fstatus;
        }
#endif
        cwist_error_t err = http_async_send_response(conn, client_fd, res);
        return (keep_alive && err.error.err_i16 == 0) ? CWIST_ASYNC_SEND_KEEPALIVE
                                                      : CWIST_ASYNC_SEND_CLOSE;
    }

    char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
    char *header_heap = NULL;
    size_t header_len =
        cwist_http_serialize_headers_alloc(res, header_buf, sizeof(header_buf), &header_heap);
    if (header_len == 0) {
        cwist_free(header_heap);
        cwist_http_response_release_ptr_body(res);
        cwist_http_response_release_file_stream(res);
        return CWIST_ASYNC_SEND_CLOSE;
    }
    const char *hdr_ptr = header_heap ? header_heap : header_buf;
    keep_alive = keep_alive && res->keep_alive;

    const bool bodyless = head_only || CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code);
    const void *body_ptr = NULL;
    size_t body_len = 0;
    if (!bodyless) {
        cwist_http_response_body_view(res, &body_ptr, &body_len);
    }

    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif

    size_t sent = 0;
    cwist_write_status_t st;
    if (!conn->https_conn && !header_heap && !bodyless && !res->use_file_stream &&
        !res->is_ptr_body && body_len > 0 && body_ptr &&
        body_len <= sizeof(header_buf) - header_len) {
        memcpy(header_buf + header_len, body_ptr, body_len);
        st = cwist_http_send_speculative(client_fd, header_buf, header_len + body_len, &sent);
    } else {
        struct iovec iov[2];
        int iov_cnt = 1;
        iov[0].iov_base = (void *)hdr_ptr;
        iov[0].iov_len = header_len;
        if (body_len > 0 && body_ptr) {
            iov[1].iov_base = (void *)body_ptr;
            iov[1].iov_len = body_len;
            iov_cnt = 2;
        }
        st = cwist_http_priv_async_write_speculative(conn, iov, iov_cnt, flags, &sent);
    }

    if (st == CWIST_WRITE_PENDING) {
        /* Pointer bodies park by reference (ownership moves to the park
         * state); everything else keeps the deep-copy remainder path.
         * On C1M HTTPS, cwist_http_priv_async_write_speculative() compacts header+body
         * when total <= 16384 into a single SSL_write(total). If that call
         * returned WANT_WRITE with sent == 0, BoringSSL requires the retry
         * length to remain total (not shrunk to header_len), so use the
         * combined deep-copy path below instead of splitting header/body. */
        bool tls_compacted_pending = conn->https_conn != NULL && (header_len + body_len) <= 16384;
        if (!tls_compacted_pending && res->is_ptr_body && body_ptr && body_len > 0 &&
            http_park_streamed_body(client_fd, conn->reactor, conn, res, hdr_ptr, header_len, sent,
                                    body_ptr, body_len, keep_alive, false)) {
            cwist_free(header_heap);
            cwist_http_response_release_ptr_body(res); /* no-op: ownership moved */
            cwist_http_response_release_file_stream(res);
            return CWIST_ASYNC_SEND_DEFERRED;
        }
        size_t total = header_len + body_len;
        size_t left = total - sent;
        http_parked_write_t w = {
            .reactor = conn->reactor,
            .conn = conn,
            .buf = cwist_alloc(left),
            .off = 0,
            .len = left,
            .deadline_sec = http_parked_write_deadline(),
            .keep_alive = keep_alive,
        };
        if (w.buf) {
            size_t hd_off = sent < header_len ? sent : header_len;
            size_t hd_left = header_len - hd_off;
            memcpy(w.buf, hdr_ptr + hd_off, hd_left);
            if (left > hd_left) {
                size_t body_off = sent > header_len ? sent - header_len : 0;
                memcpy(w.buf + hd_left, (const char *)body_ptr + body_off, left - hd_left);
            }
            if (http_parked_rearm(client_fd, &w)) {
                cwist_free(header_heap);
                cwist_http_response_release_ptr_body(res);
                cwist_http_response_release_file_stream(res);
                return CWIST_ASYNC_SEND_DEFERRED;
            }
            cwist_free(w.buf);
        }
        cwist_free(header_heap);
        cwist_http_response_release_ptr_body(res);
        cwist_http_response_release_file_stream(res);
        return CWIST_ASYNC_SEND_CLOSE;
    }

    cwist_free(header_heap);
    cwist_http_response_release_ptr_body(res);
    cwist_http_response_release_file_stream(res);
    if (st == CWIST_WRITE_DONE) {
        return keep_alive ? CWIST_ASYNC_SEND_KEEPALIVE : CWIST_ASYNC_SEND_CLOSE;
    }
    return CWIST_ASYNC_SEND_CLOSE;
}

/* --- Response write coalescing (C1M async batch path) ----------------------
 * Responses served within one reactor batch turn append to conn->obuf and
 * flush with a single speculative write when the turn exits.  A partial
 * flush deep-copies the remainder into the parked-write mechanism (the
 * batch loop must stop there; the parked drain re-arms the connection and
 * its continuation resumes the pipeline).  Cap pressure, oversized bodies,
 * file streams, deferred completions, and 100 Continue drain the stash
 * through the bounded poll wait of cwist_http_sendmsg_all instead, keeping
 * byte order without unbounded buffering. */

/**
 * @brief Append bytes to a connection's coalesced-output stash.
 * @return 0 on success, -1 when the data would exceed the coalesce cap or
 *         the stash could not be grown.
 */
int cwist_http_coalesce_append(cwist_http_async_conn_t *conn, const void *data, size_t len) {
    if (len == 0) return 0;
    if (conn->olen > CWIST_HTTP_COALESCE_MAX || len > CWIST_HTTP_COALESCE_MAX - conn->olen)
        return -1;
    if (conn->olen + len > conn->ocap) {
        size_t ncap = conn->ocap ? conn->ocap : 16384;
        while (ncap < conn->olen + len) ncap *= 2;
        if (ncap > CWIST_HTTP_COALESCE_MAX) ncap = CWIST_HTTP_COALESCE_MAX;
        char *nb = cwist_alloc(ncap);
        if (!nb) return -1;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
        if (conn->olen > 0) memcpy(nb, conn->obuf, conn->olen);
        cwist_free(conn->obuf);
        conn->obuf = nb;
        conn->ocap = ncap;
        /* Hysteresis anchor for the idle shrink: capacity was just needed. */
        conn->stash_grown_sec = cwist_fast_monotonic_sec();
    }
    memcpy(conn->obuf + conn->olen, data, len);
    conn->olen += len;
    return 0;
}

/**
 * @brief Flush the coalesced-output stash with one speculative write.
 *
 * On a partial write the unsent remainder is deep-copied into the parked
 * writer, which re-arms or closes the connection when it drains.
 * @return DONE when fully written, PARKED when deferred, ERROR otherwise.
 */
cwist_coalesce_flush_status_t
cwist_http_coalesce_flush(int client_fd, cwist_http_async_conn_t *conn, bool keep_alive) {
    if (!conn || conn->olen == 0) return CWIST_COALESCE_FLUSH_DONE;

    struct iovec iov = {.iov_base = conn->obuf, .iov_len = conn->olen};
    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif

    if (atomic_load(&cwist_http_priv_pool_stopping)) {
        /* The pool is tearing the reactor down: finish this already-built
         * batch here instead of parking bytes on a callback that cannot run.
         * A mere g_cwist_running clear keeps the workers alive for the
         * drain (#1522), so the parked-POLLOUT path stays correct there. */
        int rc = cwist_http_priv_async_write_raw(conn, client_fd, conn->obuf, conn->olen);
        conn->olen = 0;
        return rc == 0 ? CWIST_COALESCE_FLUSH_DONE : CWIST_COALESCE_FLUSH_ERROR;
    }

    size_t sent = 0;
    cwist_write_status_t st = cwist_http_priv_async_write_speculative(conn, &iov, 1, flags, &sent);
    if (st == CWIST_WRITE_DONE) {
        conn->olen = 0;
        return CWIST_COALESCE_FLUSH_DONE;
    }
    if (st == CWIST_WRITE_PENDING) {
        size_t left = conn->olen - sent;
        http_parked_write_t w = {
            .reactor = conn->reactor,
            .conn = conn,
            .buf = cwist_alloc(left),
            .off = 0,
            .len = left,
            .deadline_sec = http_parked_write_deadline(),
            .keep_alive = keep_alive,
        };
        if (w.buf) {
            memcpy(w.buf, conn->obuf + sent, left);
            if (http_parked_rearm(client_fd, &w)) {
                conn->olen = 0;
                return CWIST_COALESCE_FLUSH_PARKED;
            }
            cwist_free(w.buf);
        }
    }
    conn->olen = 0;
    return CWIST_COALESCE_FLUSH_ERROR;
}

cwist_async_send_status_t cwist_http_send_raw_async(int client_fd, cwist_http_async_conn_t *conn,
                                                    const void *data, size_t len, bool keep_alive) {
    if (client_fd < 0 || !conn || (!data && len > 0)) return CWIST_ASYNC_SEND_CLOSE;
    if (conn->olen == 0 && len == 0) {
        return keep_alive ? CWIST_ASYNC_SEND_KEEPALIVE : CWIST_ASYNC_SEND_CLOSE;
    }
    if (conn->olen > SIZE_MAX - len) {
        conn->olen = 0;
        return CWIST_ASYNC_SEND_CLOSE;
    }

    if (atomic_load(&cwist_http_priv_pool_stopping)) {
        int rc = 0;
        if (conn->olen > 0) {
            rc = cwist_http_priv_async_write_raw(conn, client_fd, conn->obuf, conn->olen);
            conn->olen = 0;
        }
        if (rc == 0 && len > 0) {
            rc = cwist_http_priv_async_write_raw(conn, client_fd, data, len);
        }
        return (rc == 0 && keep_alive) ? CWIST_ASYNC_SEND_KEEPALIVE : CWIST_ASYNC_SEND_CLOSE;
    }

    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif

    size_t total = conn->olen + len;
    if (conn->https_conn) {
        /* Copy into a stable owned buffer before the first SSL_write so any
         * parked TLS retry passes the exact same buffer address and slice. */
        char *buf = cwist_alloc(total);
        if (!buf) {
            conn->olen = 0;
            return CWIST_ASYNC_SEND_CLOSE;
        }
        if (conn->olen > 0) memcpy(buf, conn->obuf, conn->olen);
        if (len > 0) memcpy(buf + conn->olen, data, len);
        conn->olen = 0;

        struct iovec iov = {.iov_base = buf, .iov_len = total};
        size_t sent = 0;
        cwist_write_status_t st = cwist_http_priv_async_write_speculative(conn, &iov, 1, flags, &sent);
        if (st == CWIST_WRITE_DONE) {
            cwist_free(buf);
            return keep_alive ? CWIST_ASYNC_SEND_KEEPALIVE : CWIST_ASYNC_SEND_CLOSE;
        }
        if (st == CWIST_WRITE_PENDING) {
            http_parked_write_t w = {
                .reactor = conn->reactor,
                .conn = conn,
                .buf = buf,
                .off = sent,
                .len = total,
                .deadline_sec = http_parked_write_deadline(),
                .keep_alive = keep_alive,
            };
            if (http_parked_rearm(client_fd, &w)) return CWIST_ASYNC_SEND_DEFERRED;
        }
        cwist_free(buf);
        return CWIST_ASYNC_SEND_CLOSE;
    }

    struct iovec iov[2];
    int iov_cnt = 0;
    if (conn->olen > 0) {
        iov[iov_cnt].iov_base = conn->obuf;
        iov[iov_cnt].iov_len = conn->olen;
        iov_cnt++;
    }
    if (len > 0) {
        iov[iov_cnt].iov_base = (void *)data;
        iov[iov_cnt].iov_len = len;
        iov_cnt++;
    }

    size_t sent = 0;
    cwist_write_status_t st = cwist_http_priv_async_write_speculative(conn, iov, iov_cnt, flags, &sent);
    if (st == CWIST_WRITE_DONE) {
        conn->olen = 0;
        return keep_alive ? CWIST_ASYNC_SEND_KEEPALIVE : CWIST_ASYNC_SEND_CLOSE;
    }
    if (st == CWIST_WRITE_PENDING) {
        size_t left = total - sent;
        char *buf = cwist_alloc(left);
        if (buf) {
            if (sent < conn->olen) {
                size_t ob_left = conn->olen - sent;
                memcpy(buf, conn->obuf + sent, ob_left);
                if (len > 0) memcpy(buf + ob_left, data, len);
            } else {
                size_t d_off = sent - conn->olen;
                memcpy(buf, (const char *)data + d_off, len - d_off);
            }
            conn->olen = 0;
            http_parked_write_t w = {
                .reactor = conn->reactor,
                .conn = conn,
                .buf = buf,
                .off = 0,
                .len = left,
                .deadline_sec = http_parked_write_deadline(),
                .keep_alive = keep_alive,
            };
            if (http_parked_rearm(client_fd, &w)) return CWIST_ASYNC_SEND_DEFERRED;
            cwist_free(buf);
            return CWIST_ASYNC_SEND_CLOSE;
        }
    }
    conn->olen = 0;
    return CWIST_ASYNC_SEND_CLOSE;
}

/**
 * @brief Flush the coalesced-output stash, blocking in poll() until drained.
 * @return 0 on success, -1 on send failure.
 */
int cwist_http_coalesce_flush_blocking(int client_fd, cwist_http_async_conn_t *conn) {
    if (!conn || conn->olen == 0) {
        cwist_http_coalesce_clear_broken(conn);
        return 0;
    }
    int rc = cwist_http_priv_async_write_raw(conn, client_fd, conn->obuf, conn->olen);
    conn->olen = 0;
    t_broken_coalesce_conn = (rc != 0) ? conn : NULL;
    return rc;
}

/**
 * @brief Build a minimal text error response into the coalesce stash.
 * @return 0 on success, -1 when the response could not be appended.
 */
int cwist_http_coalesce_error_response(cwist_http_async_conn_t *conn, int status) {
    const char *reason = cwist_http_status_reason(status);
    if (!reason) reason = "Error";

    char buf[512];
    int n = snprintf(
        buf, sizeof(buf),
        "HTTP/1.1 %d %s\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
        status, reason, strlen(reason), reason);
    if (n <= 0) return -1;
    size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1;
    return cwist_http_coalesce_append(conn, buf, len);
}

/**
 * @brief Coalescing variant of the async send: serialize small responses
 * directly into the connection's output stash so one reactor turn flushes
 * many responses with a single write.
 *
 * Oversized responses, cap pressure, and file streams drain through the
 * bounded-blocking or parked paths instead of unbounded buffering.
 * @return KEEPALIVE / DEFERRED / CLOSE describing the connection's fate.
 */
cwist_async_send_status_t cwist_http_send_response_coalesced(int client_fd,
                                                             cwist_http_response *res,
                                                             cwist_http_async_conn_t *conn,
                                                             bool keep_alive, bool head_only) {
    if (client_fd < 0 || !res || !conn) return CWIST_ASYNC_SEND_CLOSE;
    http_async_prepare_response(conn, res);
    if (!cwist_http_response_stream_finalize(res)) keep_alive = false;

    /* File streams: drain any buffered responses ahead of the file without
     * blocking the reactor (the obuf remainder parks as the file park's
     * prefix bytes), then stream the file through the non-blocking path;
     * EAGAIN parks {fd, offset} state. */
    if (!head_only && !CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code) && res->use_file_stream) {
#if defined(__linux__)
        int flags = 0;
#if defined(MSG_NOSIGNAL)
        flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
        flags |= MSG_DONTWAIT;
#endif
        size_t sent = 0;
        cwist_write_status_t fst = CWIST_WRITE_DONE;
        if (conn->olen > 0) {
            struct iovec iov = {.iov_base = conn->obuf, .iov_len = conn->olen};
            fst = cwist_http_priv_async_write_speculative(conn, &iov, 1, flags, &sent);
        }
        if (fst == CWIST_WRITE_PENDING) {
            /* The obuf remainder plus this response's serialized headers form
             * the park's prefix; the file body resumes behind them, preserving
             * byte order and HTTP/1.1 framing. */
            char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
            char *header_heap = NULL;
            size_t header_len = cwist_http_serialize_headers_alloc(res, header_buf,
                                                                   sizeof(header_buf), &header_heap);
            if (header_len == 0) {
                cwist_free(header_heap);
                conn->olen = 0;
                cwist_http_response_release_file_stream(res);
                return CWIST_ASYNC_SEND_CLOSE;
            }
            const char *hdr_ptr = header_heap ? header_heap : header_buf;
            keep_alive = keep_alive && res->keep_alive;
            size_t obuf_left = sent < conn->olen ? conn->olen - sent : 0;
            bool parked = false;
            if (conn->https_conn && obuf_left > 0) {
                /* Freeze the in-flight obuf remainder so the pending SSL_write()
                 * retry keeps the exact same length; stage headers in next_buf. */
                char *pending = cwist_alloc(obuf_left);
                char *next_hdr = cwist_alloc(header_len);
                http_parked_write_state_t *pst = cwist_alloc(sizeof(*pst));
                if (pending && next_hdr && pst) {
                    memcpy(pending, conn->obuf + sent, obuf_left);
                    memcpy(next_hdr, hdr_ptr, header_len);
                    memset(pst, 0, sizeof(*pst));
                    pst->next_buf = next_hdr;
                    pst->next_len = header_len;
                    bool ok_state = true;
                    uint8_t mode = HTTP_PARK_INLINE;
                    bool pkeep = false;
                    if (res->use_file_stream) {
                        mode = HTTP_PARK_FILE;
                        pkeep = keep_alive;
                        pst->file_fd = res->file_stream_fd;
                        pst->file_off = res->file_stream_offset;
                        pst->file_left = res->file_stream_len;
                        if (res->file_stream_auto_close) {
                            int dupfd = dup(res->file_stream_fd);
                            if (dupfd < 0) {
                                ok_state = false;
                            } else {
                                pst->file_fd = dupfd;
                                pst->close_file_fd = true;
                            }
                        }
                    }
                    if (ok_state) {
                        http_parked_write_t w = {
                            .reactor = conn->reactor,
                            .conn = conn,
                            .buf = pending,
                            .off = 0,
                            .len = obuf_left,
                            .state = pst,
                            .deadline_sec = http_parked_write_deadline(),
                            .mode = mode,
                            .keep_alive = pkeep,
                        };
                        parked = http_parked_rearm(client_fd, &w);
                    }
                    if (!parked) {
                        if (pst->close_file_fd && pst->file_fd >= 0) close(pst->file_fd);
                        cwist_free(pending);
                        cwist_free(next_hdr);
                        cwist_free(pst);
                    }
                } else {
                    cwist_free(pending);
                    cwist_free(next_hdr);
                    cwist_free(pst);
                }
            } else if (obuf_left <= SIZE_MAX - header_len) {
                size_t prefix_len = obuf_left + header_len;
                char *prefix = cwist_alloc(prefix_len);
                if (prefix) {
                    if (obuf_left > 0) memcpy(prefix, conn->obuf + sent, obuf_left);
                    memcpy(prefix + obuf_left, hdr_ptr, header_len);
                    if (!res->use_file_stream) {
                        /* Overflow stripped the file stream and produced a bare 500. */
                        http_parked_write_t w = {
                            .reactor = conn->reactor,
                            .conn = conn,
                            .buf = prefix,
                            .off = 0,
                            .len = prefix_len,
                            .deadline_sec = http_parked_write_deadline(),
                            .keep_alive = false,
                        };
                        parked = http_parked_rearm(client_fd, &w);
                        if (!parked) cwist_free(prefix);
                    } else {
                        parked = http_park_streamed_body(client_fd, conn->reactor, conn, res, prefix,
                                                         prefix_len, 0, NULL, 0, keep_alive, true);
                        cwist_free(prefix);
                    }
                }
            }
            cwist_free(header_heap);
            conn->olen = 0;
            cwist_http_response_release_file_stream(res);
            return parked ? CWIST_ASYNC_SEND_DEFERRED : CWIST_ASYNC_SEND_CLOSE;
        }
        conn->olen = 0;
        if (fst == CWIST_WRITE_ERR) {
            cwist_http_response_release_file_stream(res);
            return CWIST_ASYNC_SEND_CLOSE;
        }
        cwist_async_send_status_t fstatus = CWIST_ASYNC_SEND_CLOSE;
        if (cwist_http_file_begin(client_fd, res, conn->reactor, conn, keep_alive, true,
                                  &fstatus) == CWIST_FILE_BEGIN_HANDLED) {
            return fstatus;
        }
#endif
        if (cwist_http_coalesce_flush_blocking(client_fd, conn) != 0) return CWIST_ASYNC_SEND_CLOSE;
        cwist_error_t err = http_async_send_response(conn, client_fd, res);
        return (keep_alive && err.error.err_i16 == 0) ? CWIST_ASYNC_SEND_KEEPALIVE
                                                      : CWIST_ASYNC_SEND_CLOSE;
    }

    const void *body_ptr = NULL;
    size_t body_len = 0;
    if (!head_only && !CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code)) {
        cwist_http_response_body_view(res, &body_ptr, &body_len);
    }

    /* Cap pressure is judged against the worst-case header size so the
     * header can be serialized directly into the coalesce buffer below,
     * skipping the stack-to-obuf copy on the common path. */
    size_t upper = (body_len > SIZE_MAX - CWIST_HTTP_MAX_HEADER_SIZE)
                       ? SIZE_MAX
                       : (CWIST_HTTP_MAX_HEADER_SIZE + body_len);
    if (conn->olen > 0 &&
        (upper > CWIST_HTTP_COALESCE_MAX || conn->olen > CWIST_HTTP_COALESCE_MAX - upper)) {
        if (conn->reactor && !atomic_load(&cwist_http_priv_pool_stopping)) {
            /* Non-blocking C1M flush (#1927): never stall the worker reactor in
             * poll(POLLOUT, 30s). If the socket cannot drain obuf immediately,
             * serialize this response and park obuf_remainder + headers + body
             * on the reactor in wire order. */
            int flags = 0;
#if defined(MSG_NOSIGNAL)
            flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
            flags |= MSG_DONTWAIT;
#endif
            struct iovec ob_iov = {.iov_base = conn->obuf, .iov_len = conn->olen};
            size_t sent = 0;
            cwist_write_status_t fst = cwist_http_priv_async_write_speculative(conn, &ob_iov, 1, flags, &sent);
            if (fst == CWIST_WRITE_DONE) {
                conn->olen = 0;
            } else if (fst == CWIST_WRITE_PENDING) {
                char hdr_stack[CWIST_HTTP_MAX_HEADER_SIZE];
                char *hdr_heap = NULL;
                size_t header_len = cwist_http_serialize_headers_alloc(res, hdr_stack,
                                                                       sizeof(hdr_stack), &hdr_heap);
                if (header_len == 0) {
                    cwist_free(hdr_heap);
                    conn->olen = 0;
                    cwist_http_response_release_ptr_body(res);
                    cwist_http_response_release_file_stream(res);
                    return CWIST_ASYNC_SEND_CLOSE;
                }
                const char *hdr_ptr = hdr_heap ? hdr_heap : hdr_stack;
                keep_alive = keep_alive && res->keep_alive;
                body_ptr = NULL;
                body_len = 0;
                if (!head_only && !CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code)) {
                    cwist_http_response_body_view(res, &body_ptr, &body_len);
                }
                size_t obuf_left = sent < conn->olen ? conn->olen - sent : 0;
                bool parked = false;
                if (conn->https_conn && obuf_left > 0) {
                    /* Freeze the in-flight obuf remainder so the pending SSL_write()
                     * retry keeps the exact same length; stage the new response in
                     * state->next_buf (and bodyref when applicable). */
                    char *pending = cwist_alloc(obuf_left);
                    http_parked_write_state_t *pst = cwist_alloc(sizeof(*pst));
                    bool use_bodyref = res->is_ptr_body && body_ptr && body_len > 0;
                    size_t next_len = use_bodyref
                                          ? header_len
                                          : (header_len <= SIZE_MAX - body_len
                                                 ? header_len + body_len
                                                 : 0);
                    char *next_buf = (next_len > 0) ? cwist_alloc(next_len) : NULL;
                    if (pending && pst && next_buf) {
                        memcpy(pending, conn->obuf + sent, obuf_left);
                        memcpy(next_buf, hdr_ptr, header_len);
                        memset(pst, 0, sizeof(*pst));
                        pst->next_buf = next_buf;
                        pst->next_len = next_len;
                        uint8_t mode = HTTP_PARK_INLINE;
                        if (use_bodyref) {
                            mode = HTTP_PARK_BODYREF;
                            pst->body = (const char *)body_ptr;
                            pst->body_off = 0;
                            pst->body_left = body_len;
                            pst->body_cleanup = res->ptr_body_cleanup;
                            pst->body_cleanup_ctx = res->ptr_body_cleanup_ctx;
                        } else if (body_len > 0 && body_ptr) {
                            memcpy(next_buf + header_len, body_ptr, body_len);
                        }
                        http_parked_write_t w = {
                            .reactor = conn->reactor,
                            .conn = conn,
                            .buf = pending,
                            .off = 0,
                            .len = obuf_left,
                            .state = pst,
                            .deadline_sec = http_parked_write_deadline(),
                            .mode = mode,
                            .keep_alive = keep_alive,
                        };
                        parked = http_parked_rearm(client_fd, &w);
                        if (parked && use_bodyref) {
                            res->is_ptr_body = false;
                            res->ptr_body = NULL;
                            res->ptr_body_len = 0;
                            res->ptr_body_cleanup = NULL;
                            res->ptr_body_cleanup_ctx = NULL;
                        }
                        if (!parked) {
                            cwist_free(pending);
                            cwist_free(next_buf);
                            cwist_free(pst);
                        }
                    } else {
                        cwist_free(pending);
                        cwist_free(next_buf);
                        cwist_free(pst);
                    }
                } else {
                    if (res->is_ptr_body && body_ptr && body_len > 0 &&
                        obuf_left <= SIZE_MAX - header_len) {
                        size_t prefix_len = obuf_left + header_len;
                        char *prefix = cwist_alloc(prefix_len);
                        if (prefix) {
                            if (obuf_left > 0) memcpy(prefix, conn->obuf + sent, obuf_left);
                            memcpy(prefix + obuf_left, hdr_ptr, header_len);
                            parked = http_park_streamed_body(client_fd, conn->reactor, conn, res,
                                                             prefix, prefix_len, 0, body_ptr,
                                                             body_len, keep_alive, false);
                            cwist_free(prefix);
                        }
                    }
                    if (!parked && obuf_left <= SIZE_MAX - header_len &&
                        obuf_left + header_len <= SIZE_MAX - body_len) {
                        size_t total_left = obuf_left + header_len + body_len;
                        http_parked_write_t w = {
                            .reactor = conn->reactor,
                            .conn = conn,
                            .buf = cwist_alloc(total_left),
                            .off = 0,
                            .len = total_left,
                            .deadline_sec = http_parked_write_deadline(),
                            .keep_alive = keep_alive,
                        };
                        if (w.buf) {
                            if (obuf_left > 0) memcpy(w.buf, conn->obuf + sent, obuf_left);
                            memcpy(w.buf + obuf_left, hdr_ptr, header_len);
                            if (body_len > 0 && body_ptr) {
                                memcpy(w.buf + obuf_left + header_len, body_ptr, body_len);
                            }
                            parked = http_parked_rearm(client_fd, &w);
                            if (!parked) cwist_free(w.buf);
                        }
                    }
                }
                cwist_free(hdr_heap);
                conn->olen = 0;
                cwist_http_response_release_ptr_body(res);
                cwist_http_response_release_file_stream(res);
                return parked ? CWIST_ASYNC_SEND_DEFERRED : CWIST_ASYNC_SEND_CLOSE;
            } else {
                conn->olen = 0;
                cwist_http_response_release_ptr_body(res);
                cwist_http_response_release_file_stream(res);
                return CWIST_ASYNC_SEND_CLOSE;
            }
        } else if (cwist_http_coalesce_flush_blocking(client_fd, conn) != 0) {
            cwist_http_response_release_ptr_body(res);
            cwist_http_response_release_file_stream(res);
            return CWIST_ASYNC_SEND_CLOSE;
        }
    }

    /* Oversized single response: serialize into a stack/heap buffer and keep
     * the speculative send with a parked remainder rather than bouncing through
     * the capped stash. */
    if (upper > CWIST_HTTP_COALESCE_MAX) {
        char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
        char *header_heap = NULL;
        size_t header_len =
            cwist_http_serialize_headers_alloc(res, header_buf, sizeof(header_buf), &header_heap);
        if (header_len == 0) {
            cwist_free(header_heap);
            cwist_http_response_release_ptr_body(res);
            cwist_http_response_release_file_stream(res);
            return CWIST_ASYNC_SEND_CLOSE;
        }
        const char *hdr_ptr = header_heap ? header_heap : header_buf;
        keep_alive = keep_alive && res->keep_alive;
        body_ptr = NULL;
        body_len = 0;
        if (!head_only && !CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code)) {
            cwist_http_response_body_view(res, &body_ptr, &body_len);
        }
        size_t total = header_len + body_len;
        struct iovec iov[2];
        int iov_cnt = 1;
        iov[0].iov_base = (void *)hdr_ptr;
        iov[0].iov_len = header_len;
        if (body_len > 0 && body_ptr) {
            iov[1].iov_base = (void *)body_ptr;
            iov[1].iov_len = body_len;
            iov_cnt = 2;
        }

        int flags = 0;
#if defined(MSG_NOSIGNAL)
        flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
        flags |= MSG_DONTWAIT;
#endif

        size_t sent = 0;
        cwist_write_status_t st = cwist_http_priv_async_write_speculative(conn, iov, iov_cnt, flags, &sent);
        if (st == CWIST_WRITE_PENDING) {
            /* Pointer bodies park by reference (ownership moves to the park
             * state); everything else keeps the deep-copy remainder path. */
            bool tls_compacted_pending =
                conn->https_conn != NULL && (header_len + body_len) <= 16384;
            if (!tls_compacted_pending && res->is_ptr_body && body_ptr && body_len > 0 &&
                http_park_streamed_body(client_fd, conn->reactor, conn, res, hdr_ptr, header_len,
                                        sent, body_ptr, body_len, keep_alive, false)) {
                cwist_free(header_heap);
                cwist_http_response_release_ptr_body(res); /* no-op: ownership moved */
                cwist_http_response_release_file_stream(res);
                return CWIST_ASYNC_SEND_DEFERRED;
            }
            size_t left = total - sent;
            http_parked_write_t w = {
                .reactor = conn->reactor,
                .conn = conn,
                .buf = cwist_alloc(left),
                .off = 0,
                .len = left,
                .deadline_sec = http_parked_write_deadline(),
                .keep_alive = keep_alive,
            };
            if (w.buf) {
                size_t hd_off = sent < header_len ? sent : header_len;
                size_t hd_left = header_len - hd_off;
                memcpy(w.buf, hdr_ptr + hd_off, hd_left);
                if (left > hd_left) {
                    size_t body_off = sent > header_len ? sent - header_len : 0;
                    memcpy(w.buf + hd_left, (const char *)body_ptr + body_off, left - hd_left);
                }
                if (http_parked_rearm(client_fd, &w)) {
                    cwist_free(header_heap);
                    cwist_http_response_release_ptr_body(res);
                    cwist_http_response_release_file_stream(res);
                    return CWIST_ASYNC_SEND_DEFERRED;
                }
                cwist_free(w.buf);
            }
            cwist_free(header_heap);
            cwist_http_response_release_ptr_body(res);
            cwist_http_response_release_file_stream(res);
            return CWIST_ASYNC_SEND_CLOSE;
        }

        cwist_free(header_heap);
        cwist_http_response_release_ptr_body(res);
        cwist_http_response_release_file_stream(res);
        if (st == CWIST_WRITE_DONE) {
            return keep_alive ? CWIST_ASYNC_SEND_KEEPALIVE : CWIST_ASYNC_SEND_CLOSE;
        }
        return CWIST_ASYNC_SEND_CLOSE;
    }

    /* Common path: serialize the header straight into the stash buffer and
     * copy the body behind it.  The cap check above guarantees
     * olen + MAX_HEADER_SIZE + body_len fits CWIST_HTTP_COALESCE_MAX, so the
     * single growth step below replaces the old serialize-to-stack then
     * memcpy-into-obuf sequence with one direct serialization. */
    if (conn->olen + upper > conn->ocap) {
        size_t ncap = conn->ocap ? conn->ocap : 16384;
        while (ncap < conn->olen + upper) ncap *= 2;
        char *nb = cwist_alloc(ncap);
        if (!nb) {
            cwist_http_response_release_ptr_body(res);
            cwist_http_response_release_file_stream(res);
            return CWIST_ASYNC_SEND_CLOSE;
        }
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
        if (conn->olen > 0) memcpy(nb, conn->obuf, conn->olen);
        cwist_free(conn->obuf);
        conn->obuf = nb;
        conn->ocap = ncap;
        /* Hysteresis anchor for the idle shrink: capacity was just needed. */
        conn->stash_grown_sec = cwist_fast_monotonic_sec();
    }
    size_t header_len = serialize_headers(res, conn->obuf + conn->olen, CWIST_HTTP_MAX_HEADER_SIZE);
    if (header_len == 0) {
        /* #1585, #1911, #1927: a header block over CWIST_HTTP_MAX_HEADER_SIZE
         * (large CSP, several 4 KiB cookies) is built on the heap and written
         * through the TLS-aware path (speculative + reactor park when running
         * on a C1M worker; cwist_http_priv_async_write_raw otherwise) so TLS sockets never
         * emit cleartext sendmsg() and reactors never stall in poll(POLLOUT). */
        char small[256];
        char *heap = NULL;
        header_len = cwist_http_serialize_headers_alloc(res, small, sizeof(small), &heap);
        const char *hdr = heap ? heap : small;
        bool is_101 = header_len >= 13 && memcmp(hdr, "HTTP/1.1 101 ", 13) == 0;
        body_ptr = NULL;
        body_len = 0;
        if (!head_only && !CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code)) {
            cwist_http_response_body_view(res, &body_ptr, &body_len);
        }
        cwist_async_send_status_t res_st = CWIST_ASYNC_SEND_CLOSE;
        if (header_len > 0) {
            bool done_keep = keep_alive && (res->keep_alive || is_101);
            bool park_keep = keep_alive && res->keep_alive;
            if (conn->reactor && !atomic_load(&cwist_http_priv_pool_stopping)) {
                int flags = 0;
#if defined(MSG_NOSIGNAL)
                flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
                flags |= MSG_DONTWAIT;
#endif
                if (conn->olen <= SIZE_MAX - header_len &&
                    conn->olen + header_len <= SIZE_MAX - body_len) {
                    size_t total = conn->olen + header_len + body_len;
                    if (conn->https_conn) {
                        char *buf = cwist_alloc(total);
                        if (buf) {
                            if (conn->olen > 0) memcpy(buf, conn->obuf, conn->olen);
                            memcpy(buf + conn->olen, hdr, header_len);
                            if (body_len > 0 && body_ptr) {
                                memcpy(buf + conn->olen + header_len, body_ptr, body_len);
                            }
                            conn->olen = 0;
                            struct iovec iov = {.iov_base = buf, .iov_len = total};
                            size_t sent = 0;
                            cwist_write_status_t wst =
                                cwist_http_priv_async_write_speculative(conn, &iov, 1, flags, &sent);
                            if (wst == CWIST_WRITE_DONE) {
                                cwist_free(buf);
                                res_st = done_keep ? CWIST_ASYNC_SEND_KEEPALIVE
                                                   : CWIST_ASYNC_SEND_CLOSE;
                            } else if (wst == CWIST_WRITE_PENDING) {
                                http_parked_write_t w = {
                                    .reactor = conn->reactor,
                                    .conn = conn,
                                    .buf = buf,
                                    .off = sent,
                                    .len = total,
                                    .deadline_sec = http_parked_write_deadline(),
                                    .keep_alive = park_keep,
                                };
                                if (http_parked_rearm(client_fd, &w)) {
                                    res_st = CWIST_ASYNC_SEND_DEFERRED;
                                } else {
                                    cwist_free(buf);
                                }
                            } else {
                                cwist_free(buf);
                            }
                        } else {
                            conn->olen = 0;
                        }
                    } else {
                        struct iovec iov[3];
                        int iov_cnt = 0;
                        if (conn->olen > 0) {
                            iov[iov_cnt].iov_base = conn->obuf;
                            iov[iov_cnt].iov_len = conn->olen;
                            iov_cnt++;
                        }
                        iov[iov_cnt].iov_base = (void *)hdr;
                        iov[iov_cnt].iov_len = header_len;
                        iov_cnt++;
                        if (body_len > 0 && body_ptr) {
                            iov[iov_cnt].iov_base = (void *)body_ptr;
                            iov[iov_cnt].iov_len = body_len;
                            iov_cnt++;
                        }
                        size_t sent = 0;
                        cwist_write_status_t wst =
                            cwist_http_priv_async_write_speculative(conn, iov, iov_cnt, flags, &sent);
                        if (wst == CWIST_WRITE_DONE) {
                            conn->olen = 0;
                            res_st = done_keep ? CWIST_ASYNC_SEND_KEEPALIVE
                                               : CWIST_ASYNC_SEND_CLOSE;
                        } else if (wst == CWIST_WRITE_PENDING) {
                            size_t left = total - sent;
                            char *buf = cwist_alloc(left);
                            if (buf) {
                                size_t dst = 0;
                                size_t skip = sent;
                                for (int i = 0; i < iov_cnt; i++) {
                                    if (skip >= iov[i].iov_len) {
                                        skip -= iov[i].iov_len;
                                        continue;
                                    }
                                    size_t copy_len = iov[i].iov_len - skip;
                                    memcpy(buf + dst, (const char *)iov[i].iov_base + skip,
                                           copy_len);
                                    dst += copy_len;
                                    skip = 0;
                                }
                                conn->olen = 0;
                                http_parked_write_t w = {
                                    .reactor = conn->reactor,
                                    .conn = conn,
                                    .buf = buf,
                                    .off = 0,
                                    .len = left,
                                    .deadline_sec = http_parked_write_deadline(),
                                    .keep_alive = park_keep,
                                };
                                if (http_parked_rearm(client_fd, &w)) {
                                    res_st = CWIST_ASYNC_SEND_DEFERRED;
                                } else {
                                    cwist_free(buf);
                                }
                            } else {
                                conn->olen = 0;
                            }
                        } else {
                            conn->olen = 0;
                        }
                    }
                } else {
                    conn->olen = 0;
                }
            } else {
                bool ok = cwist_http_coalesce_flush_blocking(client_fd, conn) == 0 &&
                          cwist_http_priv_async_write_raw(conn, client_fd, hdr, header_len) == 0 &&
                          (body_len == 0 || !body_ptr ||
                           cwist_http_priv_async_write_raw(conn, client_fd, body_ptr, body_len) == 0);
                res_st = (ok && done_keep) ? CWIST_ASYNC_SEND_KEEPALIVE : CWIST_ASYNC_SEND_CLOSE;
            }
        } else {
            conn->olen = 0;
        }
        cwist_free(heap);
        cwist_http_response_release_ptr_body(res);
        cwist_http_response_release_file_stream(res);
        return res_st;
    }
    conn->olen += header_len;
    if (body_len > 0 && body_ptr) {
        memcpy(conn->obuf + conn->olen, body_ptr, body_len);
        conn->olen += body_len;
    }

    cwist_http_response_release_ptr_body(res);
    cwist_http_response_release_file_stream(res);
    return keep_alive ? CWIST_ASYNC_SEND_KEEPALIVE : CWIST_ASYNC_SEND_CLOSE;
}

#endif /* !CWIST_PLATFORM_NO_SOCKETS (socket send paths) */

/**
 * @brief Map an HTTP status code to its RFC reason phrase.
 * @return Static reason phrase, or NULL for unknown codes.
 */
const char *cwist_http_status_reason(int status) {
    switch (status) {
        case 100: return "Continue";
        case 101: return "Switching Protocols";
        case 102: return "Processing";
        case 103: return "Early Hints";
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 203: return "Non-Authoritative Information";
        case 204: return "No Content";
        case 205: return "Reset Content";
        case 206: return "Partial Content";
        case 207: return "Multi-Status";
        case 208: return "Already Reported";
        case 226: return "IM Used";
        case 300: return "Multiple Choices";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 303: return "See Other";
        case 304: return "Not Modified";
        case 305: return "Use Proxy";
        case 307: return "Temporary Redirect";
        case 308: return "Permanent Redirect";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 402: return "Payment Required";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 406: return "Not Acceptable";
        case 407: return "Proxy Authentication Required";
        case 408: return "Request Timeout";
        case 409: return "Conflict";
        case 410: return "Gone";
        case 411: return "Length Required";
        case 412: return "Precondition Failed";
        case 413: return "Content Too Large";
        case 414: return "URI Too Long";
        case 415: return "Unsupported Media Type";
        case 416: return "Range Not Satisfiable";
        case 417: return "Expectation Failed";
        case 418: return "I'm a Teapot";
        case 421: return "Misdirected Request";
        case 422: return "Unprocessable Content";
        case 423: return "Locked";
        case 424: return "Failed Dependency";
        case 425: return "Too Early";
        case 426: return "Upgrade Required";
        case 428: return "Precondition Required";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 451: return "Unavailable For Legal Reasons";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        case 505: return "HTTP Version Not Supported";
        case 506: return "Variant Also Negotiates";
        case 507: return "Insufficient Storage";
        case 508: return "Loop Detected";
        case 510: return "Not Extended";
        case 511: return "Network Authentication Required";
        default: return NULL;
    }
}

#ifndef CWIST_PLATFORM_NO_SOCKETS /* direct socket writers */
/**
 * @brief Send a minimal error response with Connection: close, used to answer
 * malformed requests (400/413/417/431/501) before the connection is dropped.
 * @param fd Connected client socket descriptor.
 * @param status HTTP status code (reason phrase is derived from it).
 * @param msg Plain-text body; NULL falls back to the reason phrase.
 */
void cwist_http_send_error_response(int fd, int status, const char *msg) {
    if (fd < 0) return;

    const char *reason = cwist_http_status_reason(status);
    if (!reason) reason = "Error";
    if (!msg) msg = reason;

    /* The body goes out as its own iovec: formatting it into the fixed header
     * buffer truncated long messages while Content-Length still announced
     * strlen(msg), leaving the peer waiting for bytes that never came. */
    size_t msg_len = strlen(msg);
    char buf[256];
    int n = snprintf(
        buf, sizeof(buf),
        "HTTP/1.1 %d %s\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
        status, reason, msg_len);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return;

    struct iovec iov[2] = {
        {.iov_base = buf, .iov_len = (size_t)n},
        {.iov_base = (void *)msg, .iov_len = msg_len},
    };
    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif
    (void)cwist_http_sendmsg_all(fd, iov, msg_len ? 2 : 1, flags);
}

/**
 * @brief Emit the interim 100 Continue response (RFC 9110 section 10.1.1) before the
 * request body is read. Best effort: a failed write surfaces on the next recv.
 */
void cwist_http_priv_send_100_continue(int fd) {
    static const char k_continue[] = "HTTP/1.1 100 Continue\r\n\r\n";
    struct iovec iov = {.iov_base = (void *)k_continue, .iov_len = sizeof(k_continue) - 1};
    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
    (void)cwist_http_sendmsg_all(fd, &iov, 1, flags);
}

#endif /* !CWIST_PLATFORM_NO_SOCKETS (direct socket writers) */

/**
 * @brief Materialize an HTTP response into a contiguous string for debugging or TLS writes.
 * @param res Response object to stringify.
 * @return Heap-allocated response string, or NULL on invalid input.
 */
cwist_sstring *cwist_http_stringify_response(cwist_http_response *res) {
    if (!res) return NULL;
    cwist_sstring *s = cwist_sstring_create();
    if (!s) return NULL;
    char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
    /* serialize_headers returns a byte span, not a NUL-terminated string. */
    size_t header_len = serialize_headers(res, header_buf, sizeof(header_buf));
    if (header_len == 0) {
        cwist_sstring_destroy(s);
        return NULL;
    }
    cwist_error_t err = cwist_sstring_assign_len(s, header_buf, header_len);
    if (!cwist_error_is_ok(&err)) {
        cwist_error_dispose(&err);
        cwist_sstring_destroy(s);
        return NULL;
    }
    if (!CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code) && res->is_ptr_body && res->ptr_body) {
        err = cwist_sstring_append_len(s, (char *)res->ptr_body, res->ptr_body_len);
        if (!cwist_error_is_ok(&err)) {
            cwist_error_dispose(&err);
            cwist_sstring_destroy(s);
            return NULL;
        }
    } else if (!CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code) && res->body) {
        err = cwist_sstring_append_len(s, res->body->data, res->body->size);
        if (!cwist_error_is_ok(&err)) {
            cwist_error_dispose(&err);
            cwist_sstring_destroy(s);
            return NULL;
        }
    }
    return s;
}


int cwist_http_response_serialize(cwist_http_response *res, char **out, size_t *out_len) {
    if (!res || !out || !out_len) return -1;
    const bool bodyless = CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code);
    if (!bodyless && res->use_file_stream) return -1; /* streaming bodies need a socket */
    /* Chunked framing was appended at write time; auto-finalize so the
     * terminator is present even when the handler skipped end(). */
    cwist_http_response_stream_finalize(res);

    char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
    size_t header_len = serialize_headers(res, header_buf, sizeof(header_buf));
    if (header_len == 0) return -1;

    const void *body = NULL;
    size_t body_len = 0;
    if (!bodyless) {
        cwist_http_response_body_view(res, &body, &body_len);
        if (body_len > 0 && !body) return -1;
    }

    if (body_len > SIZE_MAX - header_len - 1) return -1;
    char *buf = (char *)cwist_alloc(header_len + body_len + 1);
    if (!buf) return -1;
    memcpy(buf, header_buf, header_len);
    if (body_len) memcpy(buf + header_len, body, body_len);
    buf[header_len + body_len] = '\0';
    *out = buf;
    *out_len = header_len + body_len;
    return 0;
}

/* --- Streaming producer (issue #201 Phase 1) ------------------------------ */

/**
 * @brief Body bytes a socket or TLS send path writes after the head.
 *
 * A producer stream (#1552) has its framed chunks in stream_buf, not in
 * body (stream_begin() emptied that): the view is whatever stream_buf
 * holds past stream_flushed. Otherwise it is the pointer body or body.
 */
void cwist_http_response_body_view(const cwist_http_response *res, const void **ptr, size_t *len) {
    *ptr = NULL;
    *len = 0;
    if (res->stream_mode) {
        if (res->stream_buf && res->stream_buf->data &&
            res->stream_buf->size > res->stream_flushed) {
            *ptr = res->stream_buf->data + res->stream_flushed;
            *len = res->stream_buf->size - res->stream_flushed;
        }
    } else if (res->is_ptr_body) {
        *ptr = res->ptr_body;
        *len = res->ptr_body_len;
    } else if (res->body && res->body->data) {
        *ptr = res->body->data;
        *len = res->body->size;
    }
}

/**
 * @brief Terminate a producer stream the handler left open, before a send
 *        path serializes the head.
 *
 * The socket and TLS servers send a stream as one buffered chunked body, so
 * the terminating chunk must be in stream_buf first. When it cannot be
 * appended, keep-alive is turned off so the truncated body is delimited by
 * the close instead of desynchronizing the next response.
 * @return false when the terminator could not be appended.
 */
bool cwist_http_response_stream_finalize(cwist_http_response *res) {
    if (!res || !res->stream_mode || res->stream_ended) return true;
    if (cwist_http_response_stream_end(res) == 0) return true;
    res->keep_alive = false;
    return false;
}

/** Push everything stream_buf holds past stream_flushed to the live sink,
 * serializing the head first (with Transfer-Encoding: chunked) on the first
 * call. Returns 0 on success, -1 when the sink rejects a write. */
static int cwist_response_stream_flush(cwist_http_response *res) {
    if (!res->stream_sink) return 0;
    if (!res->stream_head_sent) {
        char head_buf[CWIST_HTTP_MAX_HEADER_SIZE];
        char *head_heap = NULL;
        size_t head_len =
            cwist_http_serialize_headers_alloc(res, head_buf, sizeof(head_buf), &head_heap);
        int sink_rc = head_len == 0 ? -1
                                    : res->stream_sink(res->stream_sink_ctx,
                                                       head_heap ? head_heap : head_buf, head_len);
        cwist_free(head_heap);
        if (sink_rc != 0) return -1;
        res->stream_head_sent = true;
        if (!res->stream_mode) return -1;
    }
    size_t pending = res->stream_buf ? res->stream_buf->size - res->stream_flushed : 0;
    if (pending > 0) {
        if (res->stream_sink(res->stream_sink_ctx, res->stream_buf->data + res->stream_flushed,
                             pending) != 0)
            return -1;
        /* The sink owns those bytes now: compact so a long stream keeps
         * only its unsent tail in memory (#1552). The capacity is reused. */
        res->stream_buf->size = 0;
        if (res->stream_buf->data) res->stream_buf->data[0] = '\0';
        res->stream_flushed = 0;
    }
    return 0;
}

/**
 * @brief Switch a response to streaming mode.
 *
 * HTTP/1.1 uses chunked framing. HTTP/1.0 writes raw bytes and closes the
 * connection to delimit the body. Incompatible with pointer or file bodies.
 * @return 0 on success, -1 otherwise.
 */
int cwist_http_response_stream_begin(cwist_http_response *res) {
    if (!res || res->stream_mode || res->is_ptr_body || res->use_file_stream) return -1;
    res->stream_mode = true;
    if (res->version && res->version->data && res->version->size == 8 &&
        memcmp(res->version->data, "HTTP/1.0", 8) == 0)
        res->keep_alive = false;
    /* A body assigned before begin is discarded: streaming owns the
     * payload from here on. */
    if (res->body) res->body->size = 0; /* discard any body assigned before begin */
    return 0;
}

/**
 * @brief Append one data chunk to a streaming response.
 *
 * Frames the chunk (hex length prefix / CRLF suffix) and flushes through the
 * sink. A sink failure marks the stream failed.
 * @return 0 on success, -1 on error.
 */
int cwist_http_response_stream_write(cwist_http_response *res, const char *data, size_t len) {
    if (!res || !res->stream_mode || res->stream_ended) return -1;
    if (!data) return -1;
    if (CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code)) {
        if (cwist_response_stream_flush(res) != 0) {
            res->stream_failed = true;
            return -1;
        }
        return 0;
    }
    if (len == 0) return 0; /* an empty chunk is the terminator; never emit one mid-stream */
    if (!res->stream_buf) {
        res->stream_buf = cwist_http_sstring_create(res->arena);
        if (!res->stream_buf) {
            res->stream_failed = true;
            return -1;
        }
    }
    size_t saved_size = res->stream_buf->size;
    bool http10 = res->version && res->version->data && res->version->size == 8 &&
                  memcmp(res->version->data, "HTTP/1.0", 8) == 0;
    cwist_error_t append_err;
    if (http10) {
        append_err = cwist_sstring_append_len(res->stream_buf, data, len);
    } else {
        char frame_hdr[24];
        size_t frame_hdr_len = http_format_chunk_hdr(len, frame_hdr);
        append_err = cwist_sstring_append_len(res->stream_buf, frame_hdr, frame_hdr_len);
        if (cwist_error_is_ok(&append_err)) {
            cwist_error_dispose(&append_err);
            append_err = cwist_sstring_append_len(res->stream_buf, data, len);
        }
        if (cwist_error_is_ok(&append_err)) {
            cwist_error_dispose(&append_err);
            append_err = cwist_sstring_append_len(res->stream_buf, "\r\n", 2);
        }
    }
    if (!cwist_error_is_ok(&append_err)) {
        cwist_error_dispose(&append_err);
        res->stream_buf->size = saved_size;
        if (res->stream_buf->data) res->stream_buf->data[saved_size] = '\0';
        res->stream_failed = true;
        return -1;
    }
    cwist_error_dispose(&append_err);
    if (cwist_response_stream_flush(res) != 0) {
        res->stream_failed = true;
        return -1;
    }
    return 0;
}

/**
 * @brief Terminate a streaming response and flush.
 *
 * HTTP/1.1 writes the final zero-length chunk. HTTP/1.0 needs no trailer.
 * @return 0 on success, -1 on error.
 */
int cwist_http_response_stream_end(cwist_http_response *res) {
    if (!res || !res->stream_mode || res->stream_ended) return -1;
    if (CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code)) {
        res->stream_ended = true;
        if (cwist_response_stream_flush(res) != 0) {
            res->stream_failed = true;
            return -1;
        }
        return 0;
    }
    bool http10 = res->version && res->version->data && res->version->size == 8 &&
                  memcmp(res->version->data, "HTTP/1.0", 8) == 0;
    if (!http10) {
        if (!res->stream_buf) {
            res->stream_buf = cwist_http_sstring_create(res->arena);
            if (!res->stream_buf) {
                res->stream_failed = true;
                return -1;
            }
        }
        size_t saved_size = res->stream_buf->size;
        cwist_error_t end_err = cwist_sstring_append_len(res->stream_buf, "0\r\n\r\n", 5);
        if (!cwist_error_is_ok(&end_err)) {
            cwist_error_dispose(&end_err);
            res->stream_buf->size = saved_size;
            if (res->stream_buf->data) res->stream_buf->data[saved_size] = '\0';
            res->stream_failed = true;
            return -1;
        }
        cwist_error_dispose(&end_err);
    }
    if (cwist_response_stream_flush(res) != 0) {
        res->stream_failed = true;
        return -1;
    }
    res->stream_ended = true;
    return 0;
}



typedef struct {
    const char *ext;
    const char *mime;
} cwist_mime_entry;

static const cwist_mime_entry CWIST_MIME_TABLE[] = {{".html", "text/html; charset=utf-8"},
                                                    {".htm", "text/html; charset=utf-8"},
                                                    {".css", "text/css; charset=utf-8"},
                                                    {".js", "application/javascript"},
                                                    {".mjs", "application/javascript"},
                                                    {".json", "application/json"},
                                                    {".wasm", "application/wasm"},
                                                    {".png", "image/png"},
                                                    {".jpg", "image/jpeg"},
                                                    {".jpeg", "image/jpeg"},
                                                    {".gif", "image/gif"},
                                                    {".svg", "image/svg+xml"},
                                                    {".txt", "text/plain; charset=utf-8"},
                                                    {".ico", "image/x-icon"}};

/**
 * @brief Guess a MIME type from a filename extension.
 * @return Static MIME string; "application/octet-stream" when unknown.
 */
static const char *cwist_guess_mime(const char *file_path) {
    if (!file_path) return "application/octet-stream";
    const char *dot = strrchr(file_path, '.');
    if (!dot) {
        return "application/octet-stream";
    }
    for (size_t i = 0; i < sizeof(CWIST_MIME_TABLE) / sizeof(CWIST_MIME_TABLE[0]); i++) {
        if (strcasecmp(dot, CWIST_MIME_TABLE[i].ext) == 0) {
            return CWIST_MIME_TABLE[i].mime;
        }
    }
    return "application/octet-stream";
}

/**
 * @brief Prepare a response to serve a file either by buffering or direct streaming.
 * @param res Response object to populate.
 * @param file_path Filesystem path to the file that should be served.
 * @param content_type_hint Optional MIME type override.
 * @param out_size Optional output pointer receiving the file size in bytes.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_http_response_send_file(cwist_http_response *res, const char *file_path,
                                            const char *content_type_hint, size_t *out_size) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!res || !file_path) {
        err.error.err_i16 = -EINVAL;
        return err;
    }

    cwist_http_response_release_file_stream(res);
    cwist_http_response_release_ptr_body(res);

    int open_flags = O_RDONLY;
#ifdef O_CLOEXEC
    open_flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    open_flags |= O_NOFOLLOW;
#endif
#ifdef O_NONBLOCK
    open_flags |= O_NONBLOCK;
#endif
    int fd = open(file_path, open_flags);
    if (fd < 0) {
        err.error.err_i16 = -errno;
        return err;
    }
#ifndef O_CLOEXEC
    {
        int fd_fl = fcntl(fd, F_GETFD, 0);
        if (fd_fl >= 0) (void)fcntl(fd, F_SETFD, fd_fl | FD_CLOEXEC);
    }
#endif

    struct stat st;
    if (fstat(fd, &st) < 0) {
        err.error.err_i16 = -errno;
        close(fd);
        return err;
    }

    if (!S_ISREG(st.st_mode)) {
        close(fd);
        err.error.err_i16 = -EISDIR;
        return err;
    }
    if (st.st_size < 0) {
        close(fd);
        err.error.err_i16 = -EINVAL;
        return err;
    }

    bool endpoint_file = cwist_endpoint_has(res->endpoint_opts, CWIST_ENDPOINT_FILE);

    if (!endpoint_file && (size_t)st.st_size > CWIST_HTTP_MAX_BODY_SIZE) {
        close(fd);
        err.error.err_i16 = -EFBIG;
        return err;
    }

    size_t file_size = (size_t)st.st_size;
    bool use_fast_stream = false;

    if (file_size > 0 && endpoint_file) {
#if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__)
        res->use_file_stream = true;
        res->file_stream_fd = fd;
        res->file_stream_len = file_size;
        res->file_stream_offset = 0;
        res->file_stream_auto_close = true;
        use_fast_stream = true;
#endif
    }

    char *buffer = NULL;

    if (!use_fast_stream && file_size > 0) {
        buffer = (char *)cwist_alloc(file_size + 1);
        if (!buffer) {
            close(fd);
            err.error.err_i16 = -ENOMEM;
            return err;
        }
    }

    if (!use_fast_stream) {
        size_t total_read = 0;
        while (total_read < file_size) {
            ssize_t bytes = read(fd, buffer + total_read, file_size - total_read);
            if (bytes < 0) {
                if (errno == EINTR) continue;
                err.error.err_i16 = -errno;
                cwist_free(buffer);
                close(fd);
                return err;
            }
            if (bytes == 0) {
                err.error.err_i16 = -EIO;
                cwist_free(buffer);
                close(fd);
                return err;
            }
            total_read += (size_t)bytes;
        }
        close(fd);

        if (file_size > 0) {
            /* Adopt the read buffer as the body: no second file-size copy. */
            buffer[file_size] = '\0';
            cwist_sstring_adopt_len(res->body, buffer, file_size);
        } else {
            cwist_sstring_borrow(res->body, "", 0);
        }
    } else {
        cwist_sstring_borrow(res->body, "", 0);
    }

    const char *mime = content_type_hint ? content_type_hint : cwist_guess_mime(file_path);
    if (mime && !cwist_http_header_get(res->headers, "Content-Type")) {
        cwist_error_t hdr_err = cwist_http_header_add(&res->headers, "Content-Type", mime);
        if (!cwist_error_is_ok(&hdr_err)) {
            cwist_error_dispose(&hdr_err);
            cwist_http_response_release_file_stream(res);
            err.error.err_i16 = -ENOMEM;
            return err;
        }
        cwist_error_dispose(&hdr_err);
    }

    if (out_size) {
        *out_size = file_size;
    }

    res->status_code = CWIST_HTTP_OK;
    err.error.err_i16 = 0;
    return err;
}

/* --- Predefined Static Blobs --- */

const char CWIST_BLOB_200_OK[] =
    "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: keep-alive\r\n\r\n";
const char CWIST_BLOB_404[] =
    "HTTP/1.1 404 Not Found\r\nContent-Length: 13\r\nConnection: keep-alive\r\n\r\n404 Not Found";
const char CWIST_BLOB_500[] =
    "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 21\r\nConnection: close\r\n\r\nInternal Server Error";

/* --- Socket Manipulation --- */
/* Everything from here on is the socket server runtime: WASI preview1 has
 * no sockets, so the whole section compiles out there. WASM hosts drive
 * requests through cwist_app_dispatch_memory() instead. */
#ifndef CWIST_PLATFORM_NO_SOCKETS

bool cwist_reuseport_enabled(void) {
    const char *env = getenv("CWIST_REUSEPORT");
    if (!env) return true;
    return !(env[0] == '0' || strcmp(env, "false") == 0);
}

/**
 * @brief Create, configure, bind, and listen on an IPv4 TCP socket.
 * @param sockv4 Output sockaddr structure populated for the bind call.
 * @param address IPv4 address string to bind.
 * @param port TCP port to listen on.
 * @param backlog Listen backlog passed to listen(2).
 * @return Listening socket fd on success, or a negative CWIST socket error code.
 */
int cwist_make_socket_ipv4(struct sockaddr_in *sockv4, const char *address, uint16_t port,
                           uint16_t backlog) {
    int server_fd = -1;
    int opt = 1;

    if (!address || inet_pton(AF_INET, address, &sockv4->sin_addr) != 1) {
        return CWIST_HTTP_UNAVAILABLE_ADDRESS;
    }

    if ((server_fd = socket(AF_INET, SOCK_STREAM, 0)) < 0) {
        cJSON *err_json = cJSON_CreateObject();
        cJSON_AddStringToObject(err_json, "err", "Failed to create IPv4 socket");
        char *cjson_error_log = cJSON_Print(err_json);
        perror(cjson_error_log);
        cwist_free(cjson_error_log);
        cJSON_Delete(err_json);

        return CWIST_CREATE_SOCKET_FAILED;
    }

    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt))) {
        cJSON *err_json = cJSON_CreateObject();
        cJSON_AddStringToObject(err_json, "err", "Failed to set up IPv4 socket options");
        char *cjson_error_log = cJSON_Print(err_json);
        perror(cjson_error_log);
        cwist_free(cjson_error_log);
        cJSON_Delete(err_json);
        close(server_fd);
        return CWIST_HTTP_SETSOCKOPT_FAILED;
    }

#if defined(SO_REUSEPORT)
    if (cwist_reuseport_enabled()) {
        setsockopt(server_fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
    }
#endif

#if defined(__APPLE__) || defined(__FreeBSD__)
#ifdef SO_NOSIGPIPE
    int no_sig_pipe = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_NOSIGPIPE, &no_sig_pipe, sizeof(no_sig_pipe));
#endif
#endif

    sockv4->sin_family = AF_INET;
    sockv4->sin_port = htons(port);

    if (bind(server_fd, (struct sockaddr *)sockv4, sizeof(struct sockaddr_in)) < 0) {
        cJSON *err_json = cJSON_CreateObject();
        cJSON_AddStringToObject(err_json, "err", "Failed to bind IPv4 socket");
        char *cjson_error_log = cJSON_Print(err_json);
        perror(cjson_error_log);
        cwist_free(cjson_error_log);
        cJSON_Delete(err_json);
        close(server_fd);
        return CWIST_HTTP_BIND_FAILED;
    }

    if (listen(server_fd, backlog) < 0) {
        cJSON *err_json = cJSON_CreateObject();
        char err_msg[128];
        char err_format[128] = "Failed to listen at %s:%d";
        snprintf(err_msg, 127, err_format, address, port);

        cJSON_AddStringToObject(err_json, "err", err_msg);
        char *cjson_error_log = cJSON_Print(err_json);
        perror(cjson_error_log);
        cwist_free(cjson_error_log);
        cJSON_Delete(err_json);
        close(server_fd);
        return CWIST_HTTP_LISTEN_FAILED;
    }

    return server_fd;
}

/**
 * @brief Check that the IPv4 wildcard address is free on @p port.
 *
 * On Linux, binding [::] with IPV6_V6ONLY off conflicts with a listener on
 * 0.0.0.0 of the same port, so the dual-stack bind itself fails. On macOS and
 * the BSDs, [::] and 0.0.0.0 count as different addresses when both sockets
 * set SO_REUSEADDR, so the dual-stack bind succeeds while IPv4 clients keep
 * reaching the other listener. Binding a throwaway IPv4 socket with the same
 * options detects that case there.
 *
 * @param port Port in host byte order.
 * @return false when 0.0.0.0:port is in use, true otherwise (including when
 *         no IPv4 socket can be created, as on an IPv6-only host).
 */
static bool cwist_ipv4_wildcard_port_free(uint16_t port) {
#if defined(__linux__)
    (void)port;
    return true;
#else
    if (port == 0) return true;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return true;
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#if defined(SO_REUSEPORT)
    if (cwist_reuseport_enabled()) setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
#endif
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_ANY);
    sin.sin_port = htons(port);
    bool free_port = bind(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0 || errno != EADDRINUSE;
    close(fd);
    return free_port;
#endif
}

int cwist_make_socket_dual(struct sockaddr_in6 *sockv6, const char *address, uint16_t port,
                           uint16_t backlog) {
    if (!sockv6 || !address) return CWIST_HTTP_UNAVAILABLE_ADDRESS;
    memset(sockv6, 0, sizeof(*sockv6));
    sockv6->sin6_family = AF_INET6;
    sockv6->sin6_port = htons(port);
    if (strcmp(address, "0.0.0.0") == 0) {
        sockv6->sin6_addr = in6addr_any;
    } else if (inet_pton(AF_INET6, address, &sockv6->sin6_addr) != 1) {
        return CWIST_HTTP_UNAVAILABLE_ADDRESS;
    }

    int server_fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (server_fd < 0) return CWIST_CREATE_SOCKET_FAILED;
    int opt = 1;
    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) != 0) {
        close(server_fd);
        return CWIST_HTTP_SETSOCKOPT_FAILED;
    }
    opt = 0;
    setsockopt(server_fd, IPPROTO_IPV6, IPV6_V6ONLY, &opt, sizeof(opt));
    opt = 1;
#if defined(SO_REUSEPORT)
    if (cwist_reuseport_enabled())
        setsockopt(server_fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
#endif
#if defined(__APPLE__) || defined(__FreeBSD__)
#ifdef SO_NOSIGPIPE
    setsockopt(server_fd, SOL_SOCKET, SO_NOSIGPIPE, &opt, sizeof(opt));
#endif
#endif

    if (IN6_IS_ADDR_UNSPECIFIED(&sockv6->sin6_addr) && !cwist_ipv4_wildcard_port_free(port)) {
        close(server_fd);
        return CWIST_HTTP_BIND_FAILED;
    }
    if (bind(server_fd, (struct sockaddr *)sockv6, sizeof(*sockv6)) != 0) {
        close(server_fd);
        return CWIST_HTTP_BIND_FAILED;
    }
    if (listen(server_fd, backlog) != 0) {
        close(server_fd);
        return CWIST_HTTP_LISTEN_FAILED;
    }
    return server_fd;
}

/**
 * @brief Decide whether an accept(2) error should be treated as transient.
 * @param err errno value returned by accept(2).
 * @return true when the caller should retry the accept loop.
 */
static bool cwist_accept_error_should_retry(int err) {
    switch (err) {
        case EINTR:
        case EAGAIN:
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
        case EWOULDBLOCK:
#endif
        case ECONNABORTED:
#ifdef ECONNRESET
        case ECONNRESET:
#endif
#ifdef EPROTO
        case EPROTO:
#endif
            return true;
        case EMFILE:
        case ENFILE:
        case ENOBUFS:
        case ENOMEM: return true;
        default: return false;
    }
}

/**
 * @brief Apply a small sleep when repeated accept failures suggest resource pressure
 *        or an unexpected error.
 * @param err errno value returned by accept(2).
 */
static void cwist_accept_error_backoff(int err) {
    switch (err) {
        case EINTR:
        case EAGAIN:
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
        case EWOULDBLOCK:
#endif
        case ECONNABORTED:
#ifdef ECONNRESET
        case ECONNRESET:
#endif
#ifdef EPROTO
        case EPROTO:
#endif
            break;
        case EMFILE:
        case ENFILE:
        case ENOBUFS:
        case ENOMEM: {
            fprintf(stderr, "[CWIST] accept() backoff triggered: %s\n", strerror(err));
            struct timespec ts;
            ts.tv_sec = 0;
            ts.tv_nsec = 50 * 1000 * 1000; // 50ms
            nanosleep(&ts, NULL);
            break;
        }
        default: {
            fprintf(stderr, "[CWIST] accept() unexpected error backoff: %s\n", strerror(err));
            struct timespec ts;
            ts.tv_sec = 0;
            ts.tv_nsec = 50 * 1000 * 1000; // 50ms
            nanosleep(&ts, NULL);
            break;
        }
    }
}

#if !defined(CWIST_PLATFORM_NO_PROC)
#if defined(__linux__)
/**
 * @brief Return the current process thread count from /proc/self/status, or -1 if unavailable.
 */
static long http_process_thread_count(void) {
    FILE *fp = fopen("/proc/self/status", "r");
    if (!fp) return -1;
    char line[128];
    long threads = -1;
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "Threads:", 8) == 0) {
            char *end = NULL;
            long v = strtol(line + 8, &end, 10);
            if (end != line + 8 && v > 0) threads = v;
            break;
        }
    }
    fclose(fp);
    return threads;
}
#endif

/**
 * @brief Service one accepted client in a forked child process.
 * @note Callers must ensure the parent process is single-threaded and has
 *       child reaping configured (e.g. SIGCHLD with SA_NOCLDWAIT).
 * @param server_fd Listening socket descriptor to close in the child.
 * @param client_fd Accepted client socket descriptor.
 * @param handler_func Request handler callback.
 * @param ctx Opaque callback context.
 */
static void handle_client_forking(int server_fd, int client_fd, void (*handler_func)(int, void *),
                                  void *ctx) {
    pid_t pid = fork();
    if (pid == 0) {
        if (server_fd >= 0) close(server_fd);
        handler_func(client_fd, ctx);
        close(client_fd);
        _exit(0);
    } else {
        close(client_fd);
    }
}
#endif /* __wasi__ (no fork) */

#if defined(__SANITIZE_THREAD__)
#define HTTP_ACCEPT_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define HTTP_ACCEPT_TSAN 1
#endif
#endif

#ifdef HTTP_ACCEPT_TSAN
#define HTTP_ACCEPT_WAIT_MS 100
#else
#define HTTP_ACCEPT_WAIT_MS (-1)
#endif

/**
 * @brief accept(2) for the blocking classic/forking server loops.
 *
 * Under ThreadSanitizer only, wait for the listener with a bounded poll()
 * first: TSan delivers an asynchronous signal only when the interrupted
 * thread leaves its blocking call, so a SIGTERM to a server parked in
 * accept() would never run the shutdown handler (#351). Other builds call
 * accept() directly, with no extra syscall.
 * @return accept()'s result; -1 with EINTR when the server stopped while
 *         waiting (TSan builds).
 */
static int http_accept_blocking(int server_fd) {
#ifdef HTTP_ACCEPT_TSAN
    struct pollfd pfd = {.fd = server_fd, .events = POLLIN};
    while (atomic_load(&g_cwist_running)) {
        int r = poll(&pfd, 1, HTTP_ACCEPT_WAIT_MS);
        if (r > 0 || (r < 0 && errno != EINTR)) break;
    }
    if (!atomic_load(&g_cwist_running)) {
        errno = EINTR;
        return -1;
    }
#endif
#if defined(__linux__) && defined(SOCK_CLOEXEC)
    return accept4(server_fd, NULL, NULL, SOCK_CLOEXEC);
#else
    int client_fd = accept(server_fd, NULL, NULL);
    if (client_fd >= 0) {
        int fd_fl = fcntl(client_fd, F_GETFD, 0);
        if (fd_fl >= 0) fcntl(client_fd, F_SETFD, fd_fl | FD_CLOEXEC);
    }
    return client_fd;
#endif
}

/**
 * @brief Accept one client connection and dispatch it according to the current server strategy.
 * @param server_fd Listening server socket.
 * @param sockv4 Scratch sockaddr buffer for accept(2).
 * @param handler_func Callback that handles one accepted client.
 * @param ctx Opaque callback context.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_accept_socket(int server_fd, struct sockaddr *sockv4,
                                  void (*handler_func)(int client_fd, void *), void *ctx) {
    int client_fd = -1;
    /* A dual-stack listener reports sockaddr_in6 peers.  accept(2) writes the
     * real address length back, so the length is reset for every call. */
    struct sockaddr_storage peer_addr;
    bool fatal = false;

    while (atomic_load(&g_cwist_running)) {
        socklen_t addrlen = sizeof(peer_addr);
#if defined(__linux__) && defined(SOCK_CLOEXEC)
        client_fd = accept4(server_fd, (struct sockaddr *)&peer_addr, &addrlen, SOCK_CLOEXEC);
#else
        client_fd = accept(server_fd, (struct sockaddr *)&peer_addr, &addrlen);
#endif
        if (client_fd < 0) {
            int accept_err = errno;
            if (accept_err == EINTR) continue;
            if (accept_err == EBADF || accept_err == EINVAL || accept_err == ENOTSOCK) {
                fprintf(stderr, "Fatal socket error %d. Exiting accept loop.\n", accept_err);
                fatal = true;
                break;
            }
            cwist_accept_error_backoff(accept_err);
            continue;
        }
#if !defined(__linux__) || !defined(SOCK_CLOEXEC)
        {
            int fd_fl = fcntl(client_fd, F_GETFD, 0);
            if (fd_fl >= 0) fcntl(client_fd, F_SETFD, fd_fl | FD_CLOEXEC);
        }
#endif

        if (sockv4) {
            memset(sockv4, 0, sizeof(struct sockaddr_in));
            if (addrlen <= sizeof(struct sockaddr_in)) {
                memcpy(sockv4, &peer_addr, (size_t)addrlen);
            } else {
                sockv4->sa_family = AF_UNSPEC;
            }
        }

        int nodelay = 1;
        setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

        handler_func(client_fd, ctx);
    }

    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = fatal ? -1 : 0;
    return err;
}

/**
 * @brief Run the main HTTP accept loop using the configured concurrency strategy.
 * @param server_fd Listening server socket.
 * @param config Server concurrency configuration flags.
 * @param handler Callback that handles one accepted client.
 * @param ctx Opaque callback context.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_http_server_loop(int server_fd, cwist_server_config *config,
                                     void (*handler)(int, void *), void *ctx) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!config || server_fd < 0 || !handler) {
        err.error.err_i16 = -1;
        return err;
    }

#if !defined(CWIST_PLATFORM_NO_PROC)
    if (config->use_forking) {
        if (!atomic_load(&g_cwist_running)) {
            err.error.err_i16 = 0;
            return err;
        }
#if defined(__linux__)
        if (http_process_thread_count() > 1) {
            fprintf(stderr, "[CWIST] use_forking requires a single-threaded parent process\n");
            err.error.err_i16 = -1;
            return err;
        }
#endif
        struct sigaction old_sa;
        if (sigaction(SIGCHLD, NULL, &old_sa) == 0 && old_sa.sa_handler == SIG_DFL &&
            !(old_sa.sa_flags & SA_NOCLDWAIT)) {
            struct sigaction sa;
            memset(&sa, 0, sizeof(sa));
            sa.sa_handler = SIG_DFL;
            sa.sa_flags = SA_NOCLDWAIT | SA_RESTART;
            sigemptyset(&sa.sa_mask);
            (void)sigaction(SIGCHLD, &sa, NULL);
        }
        while (atomic_load(&g_cwist_running)) {
            int client_fd = http_accept_blocking(server_fd);
            if (client_fd < 0) {
                int accept_err = errno;
                if (accept_err == EINTR) continue;
                if (accept_err == EBADF || accept_err == EINVAL || accept_err == ENOTSOCK) break;
                if (cwist_accept_error_should_retry(accept_err)) {
                    cwist_accept_error_backoff(accept_err);
                    continue;
                }
                err.error.err_i16 = -1;
                return err;
            }
            int nodelay = 1;
            setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
            handle_client_forking(server_fd, client_fd, handler, ctx);
        }
        err.error.err_i16 = 0;
        return err;
    }
#endif /* __wasi__ (no fork) */

    if (config->use_threading) {
        /* This loop submits to the classic dynamic pool, so initialise that
         * pool whatever CWIST_C1M_MODE says (cwist_app_listen_ex() may have
         * overridden it). */
        if (cwist_http_pool_init_mode(false) != 0) {
            err.error.err_i16 = -1;
            return err;
        }
        while (atomic_load(&g_cwist_running)) {
            int client_fd = http_accept_blocking(server_fd);
            if (client_fd < 0) {
                int accept_err = errno;
                if (accept_err == EINTR) continue;
                if (accept_err == EBADF || accept_err == EINVAL || accept_err == ENOTSOCK) break;
                if (cwist_accept_error_should_retry(accept_err)) {
                    cwist_accept_error_backoff(accept_err);
                    continue;
                }
                cwist_accept_error_backoff(accept_err);
                continue;
            }
            int nodelay = 1;
            setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
            cwist_http_pool_submit(client_fd, handler, ctx);
        }
        cwist_http_pool_destroy();
        err.error.err_i16 = 0;
        return err;
    }

#ifdef __linux__
    if (config->use_epoll) {
        int flags = fcntl(server_fd, F_GETFL, 0);
        if (flags >= 0) fcntl(server_fd, F_SETFL, flags | O_NONBLOCK);

        int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
        if (epoll_fd < 0) {
            err.error.err_i16 = -1;
            return err;
        }
        struct epoll_event event;
        event.events = EPOLLIN | EPOLLET;
        event.data.fd = server_fd;
        if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, server_fd, &event) < 0) {
            close(epoll_fd);
            err.error.err_i16 = -1;
            return err;
        }

        while (atomic_load(&g_cwist_running)) {
            struct epoll_event events[1024];
            /* Bounded under TSan so a deferred SIGTERM gets to run; see
             * http_accept_blocking(). */
            int count = epoll_wait(epoll_fd, events, 1024, HTTP_ACCEPT_WAIT_MS);
            if (count < 0) {
                if (errno == EINTR) continue;
                if (errno == EBADF) break;
                break;
            }
            for (int i = 0; i < count; i++) {
                if (events[i].data.fd == server_fd) {
                    while (1) {
#if defined(SOCK_CLOEXEC)
                        int client_fd = accept4(server_fd, NULL, NULL, SOCK_CLOEXEC);
#else
                        int client_fd = accept(server_fd, NULL, NULL);
#endif
                        if (client_fd >= 0) {
                            int nodelay = 1;
                            setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay,
                                       sizeof(nodelay));
                            handler(client_fd, ctx);
                        } else {
                            int accept_err = errno;
                            if (accept_err == EAGAIN || accept_err == EWOULDBLOCK) break;
                            if (accept_err == EBADF || accept_err == EINVAL ||
                                accept_err == ENOTSOCK)
                                goto epoll_exit;
                            if (accept_err == EINTR) continue;
                            if (cwist_accept_error_should_retry(accept_err)) {
                                cwist_accept_error_backoff(accept_err);
                                continue;
                            }
                            err.error.err_i16 = -1;
                            close(epoll_fd);
                            return err;
                        }
                    }
                }
            }
        }
    epoll_exit:
        close(epoll_fd);
        err.error.err_i16 = 0;
        return err;
    }
#endif

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    if (config->use_epoll) {
        int flags = fcntl(server_fd, F_GETFL, 0);
        if (flags >= 0) fcntl(server_fd, F_SETFL, flags | O_NONBLOCK);

        int kqueue_fd = kqueue();
        if (kqueue_fd < 0) {
            err.error.err_i16 = -1;
            return err;
        }
        {
            int kq_fl = fcntl(kqueue_fd, F_GETFD, 0);
            if (kq_fl >= 0) fcntl(kqueue_fd, F_SETFD, kq_fl | FD_CLOEXEC);
        }
        struct kevent change;
        EV_SET(&change, server_fd, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, NULL);
        if (kevent(kqueue_fd, &change, 1, NULL, 0, NULL) < 0) {
            close(kqueue_fd);
            err.error.err_i16 = -1;
            return err;
        }

        while (atomic_load(&g_cwist_running)) {
            struct kevent events[16];
            /* Bounded under TSan so a deferred SIGTERM gets to run; see
             * http_accept_blocking(). */
#ifdef HTTP_ACCEPT_TSAN
            const struct timespec wait_ts = {HTTP_ACCEPT_WAIT_MS / 1000,
                                             (HTTP_ACCEPT_WAIT_MS % 1000) * 1000000L};
            const struct timespec *wait_ptr = &wait_ts;
#else
            const struct timespec *wait_ptr = NULL;
#endif
            int count = kevent(kqueue_fd, NULL, 0, events, 16, wait_ptr);
            if (count < 0) {
                if (errno == EINTR) continue;
                if (errno == EBADF) break;
                break;
            }
            for (int i = 0; i < count; i++) {
                if ((int)events[i].ident == server_fd) {
                    while (1) {
                        int client_fd = accept(server_fd, NULL, NULL);
                        if (client_fd >= 0) {
                            int fd_fl = fcntl(client_fd, F_GETFD, 0);
                            if (fd_fl >= 0) fcntl(client_fd, F_SETFD, fd_fl | FD_CLOEXEC);
                            int nodelay = 1;
                            setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay,
                                       sizeof(nodelay));
                            handler(client_fd, ctx);
                        } else {
                            int accept_err = errno;
                            if (accept_err == EAGAIN || accept_err == EWOULDBLOCK) break;
                            if (accept_err == EBADF || accept_err == EINVAL ||
                                accept_err == ENOTSOCK)
                                goto kq_exit;
                            if (accept_err == EINTR) continue;
                            if (cwist_accept_error_should_retry(accept_err)) {
                                cwist_accept_error_backoff(accept_err);
                                continue;
                            }
                            err.error.err_i16 = -1;
                            close(kqueue_fd);
                            return err;
                        }
                    }
                }
            }
        }
    kq_exit:
        close(kqueue_fd);
        err.error.err_i16 = 0;
        return err;
    }
#endif

    return cwist_accept_socket(server_fd, NULL, handler, ctx);
}
#endif /* __wasi__ (socket server runtime) */
