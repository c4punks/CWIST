#ifndef CWIST_HTTP_PATH_DECODE_H
#define CWIST_HTTP_PATH_DECODE_H

#include <cwist/core/mem/alloc.h>
#include <cwist/core/sstring/sstring.h>
#include <stddef.h>
#include <string.h>

static inline int cwist_http_origin_target_is_valid(const char *path, size_t len) {
    if (!path || len == 0) return 0;
    if (path[0] != '/' && !(len == 1 && path[0] == '*')) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)path[i];
        /* The same octet rule as the HTTP/1 request-line (RFC 9112
         * section 3): raw octets above 0x7e and the backslash are outside
         * the URI grammar (RFC 3986 sections 2 and 3.3). */
        if (c <= 0x20 || c >= 0x7f || c == '#' || c == '\\') return 0;
        if (c == '%') {
            if (i + 2 >= len) return 0;
            unsigned char hi = (unsigned char)path[i + 1];
            unsigned char lo = (unsigned char)path[i + 2];
            int hi_hex = (hi >= '0' && hi <= '9') || (hi >= 'a' && hi <= 'f') ||
                         (hi >= 'A' && hi <= 'F');
            int lo_hex = (lo >= '0' && lo <= '9') || (lo >= 'a' && lo <= 'f') ||
                         (lo >= 'A' && lo <= 'F');
            if (!hi_hex || !lo_hex) return 0;
            i += 2;
        }
    }
    return 1;
}

static inline int cwist_http_path_segment_decode(const char *src, size_t len, char **decoded) {
    if (decoded) *decoded = NULL;
    char *out = decoded ? (char *)cwist_alloc(len + 1) : NULL;
    if (decoded && !out) return -1;

    size_t i = 0;
    size_t j = 0;
    while (i < len) {
        unsigned char c = (unsigned char)src[i];
        if (c == '%') {
            if (i + 2 >= len) goto invalid;
            unsigned char hi = (unsigned char)src[i + 1];
            unsigned char lo = (unsigned char)src[i + 2];
            if (hi >= '0' && hi <= '9') hi = (unsigned char)(hi - '0');
            else if (hi >= 'A' && hi <= 'F') hi = (unsigned char)(hi - 'A' + 10);
            else if (hi >= 'a' && hi <= 'f') hi = (unsigned char)(hi - 'a' + 10);
            else goto invalid;
            if (lo >= '0' && lo <= '9') lo = (unsigned char)(lo - '0');
            else if (lo >= 'A' && lo <= 'F') lo = (unsigned char)(lo - 'A' + 10);
            else if (lo >= 'a' && lo <= 'f') lo = (unsigned char)(lo - 'a' + 10);
            else goto invalid;
            c = (unsigned char)((hi << 4) | lo);
            i += 3;
        } else {
            i++;
        }
        if (c < 0x20 || c == 0x7f) goto invalid;
        if (out) out[j] = (char)c;
        j++;
    }
    if (out) {
        out[j] = '\0';
        *decoded = out;
    }
    return 0;

invalid:
    cwist_free(out);
    return -1;
}

/*
 * Request-path normalization (#1553).
 *
 * Routing on the raw request-target let equivalent spellings such as
 * "//admin", "/./admin", "/x/../admin", "/%61dmin" or "/admin/." miss an
 * exact route (and its middleware) and fall through to a wildcard. The
 * router, middleware and static handlers therefore all see one canonical
 * path, built as follows:
 *
 *  1. RFC 3986 section 6.2.2.2: percent-encoded unreserved characters
 *     (ALPHA, DIGIT, "-", ".", "_", "~") are decoded. Every other %XX
 *     stays encoded with its hex digits upper-cased (section 6.2.2.1), so
 *     "%2F" never becomes a segment separator. A malformed "%" is left as
 *     is.
 *  2. Runs of "/" are merged into one (as nginx merge_slashes does).
 *  3. RFC 3986 section 5.2.4: "." and ".." segments are removed. A ".."
 *     that would climb above the root is rejected instead of clamped.
 *
 * Only targets that start with "/" are touched; "*" (OPTIONS) and other
 * forms pass through unchanged.
 */

static inline int cwist_http_path_hexval(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static inline int cwist_http_path_is_unreserved(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '.' || c == '_' || c == '~';
}

/**
 * @brief Cheap pre-check: could @p path change under normalization?
 * False positives (e.g. "/.well-known") only cost the full pass.
 */
static inline int cwist_http_path_needs_normalize(const char *path, size_t len) {
    if (!path || len == 0 || path[0] != '/') return 0;
    for (size_t i = 0; i < len; i++) {
        char c = path[i];
        if (c == '%') return 1;
        if (c == '/' && i + 1 < len && (path[i + 1] == '/' || path[i + 1] == '.')) return 1;
    }
    return 0;
}

/**
 * @brief Normalize @p len bytes of @p in into @p out (at least @p len + 1
 *        bytes; the result is never longer than the input).
 * @return 0 on success with *out_len set and out NUL-terminated, -1 when a
 *         ".." segment climbs above the root.
 */
static inline int cwist_http_path_normalize(const char *in, size_t len, char *out,
                                            size_t *out_len) {
    if (!in || len == 0 || in[0] != '/') {
        if (len) memcpy(out, in, len);
        out[len] = '\0';
        *out_len = len;
        return 0;
    }
    /* Pass 1: percent-encoding normalization into out. */
    size_t n = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '%' && i + 2 < len) {
            int hi = cwist_http_path_hexval((unsigned char)in[i + 1]);
            int lo = cwist_http_path_hexval((unsigned char)in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                unsigned char v = (unsigned char)((hi << 4) | lo);
                if (cwist_http_path_is_unreserved(v)) {
                    out[n++] = (char)v;
                } else {
                    static const char hex[] = "0123456789ABCDEF";
                    out[n++] = '%';
                    out[n++] = hex[hi];
                    out[n++] = hex[lo];
                }
                i += 2;
                continue;
            }
        }
        out[n++] = (char)c;
    }
    /* Pass 2, in place: merge slashes and remove dot segments. The write
     * cursor never passes the read cursor. */
    size_t w = 0;
    size_t r = 0;
    int trailing = 0;
    while (r < n) {
        while (r < n && out[r] == '/') r++; /* merge "//" */
        size_t seg = r;
        while (r < n && out[r] != '/') r++;
        size_t seg_len = r - seg;
        int last = r >= n;
        if (seg_len == 0) {
            trailing = 1; /* path ended in "/" */
            continue;
        }
        if (seg_len == 1 && out[seg] == '.') {
            trailing = last;
            continue;
        }
        if (seg_len == 2 && out[seg] == '.' && out[seg + 1] == '.') {
            if (w == 0) return -1; /* above the root */
            while (w > 0 && out[w - 1] != '/') w--;
            if (w > 0) w--; /* drop the "/" that began the popped segment */
            trailing = last;
            continue;
        }
        out[w++] = '/';
        memmove(out + w, out + seg, seg_len);
        w += seg_len;
        trailing = 0;
    }
    if (w == 0 || trailing) out[w++] = '/';
    out[w] = '\0';
    *out_len = w;
    return 0;
}

/* Slow path of cwist_http_request_path_normalize(), kept out of line: the
 * caller is inlined into the request routing frame, and a scratch buffer
 * there would cost every request its stack even though few paths need
 * normalizing (it added about 440 bytes of stack on the bare-metal smoke
 * firmware). The scratch copy lives on the heap for the same reason. */
__attribute__((noinline, unused)) static int cwist_http_request_path_normalize_slow(
    cwist_sstring *path) {
    char *buf = (char *)cwist_alloc(path->size + 1);
    if (!buf) return -2;
    size_t out_len = 0;
    int rc = cwist_http_path_normalize(path->data, path->size, buf, &out_len);
    if (rc == 0 && (out_len != path->size || memcmp(buf, path->data, out_len) != 0)) {
        cwist_error_t err = cwist_sstring_assign_len(path, buf, out_len);
        if (!cwist_error_is_ok(&err)) rc = -2;
        cwist_error_dispose(&err);
    }
    cwist_free(buf);
    return rc;
}

/**
 * @brief Normalize a request path in place (see cwist_http_path_normalize).
 * The common already-canonical path costs one scan, no allocation and no
 * scratch stack; a borrowed sstring is detached only when the path actually
 * changes.
 * @return 0 on success, -1 when the path climbs above the root (answer
 *         400), -2 on allocation failure.
 */
static inline int cwist_http_request_path_normalize(cwist_sstring *path) {
    if (!path || !path->data || !cwist_http_path_needs_normalize(path->data, path->size)) return 0;
    return cwist_http_request_path_normalize_slow(path);
}

#endif
