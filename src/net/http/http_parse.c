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
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/arena.h>
#include <cwist/core/mem/gc.h>
#include <cwist/core/log.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/sys/err/cwist_err.h>
#include <cwist/sys/metrics/metrics.h>
#include "simd_parser.h"
#include "async_internal.h"
#include "http_header_internal.h"
#include "http_date_internal.h"
#include "http_live.h"
#include "../../sys/io/reactor_rx.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#ifndef CWIST_BAREMETAL
#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#endif

bool cwist_http_expect_continue_due(const cwist_http_request *req, size_t body_received) {
    if (!req || !req->expect_100_seen) return false;
    /* RFC 9110 section 10.1.1: the client is holding back content. */
    if ((size_t)req->content_length > body_received ||
        (req->te_chunked_seen && req->content_length == 0))
        return true;
    /* RFC 9110 section 7.8: with Upgrade and Expect: 100-continue, the 100
     * MUST precede a 101. Whether the upgrade is taken is only known once
     * the route runs, and section 10.1.1 lets a server send 100 even when
     * the framing shows no content, so send it whenever Upgrade is there. */
    return cwist_http_header_get(req->headers, "Upgrade") != NULL;
}

static bool http_is_token_char(unsigned char c) {
    return cwist_http_priv_tchar_lut[c] != 0;
}

/* Longest method CWIST implements: "OPTIONS" and "CONNECT". Every other
 * method is answered 501 before routing (internal_route_handler). */
#define HTTP_MAX_METHOD_LEN 7

bool cwist_http_method_overlong(const char *buf, size_t len) {
    if (!buf) return false;
    size_t i = 0;
    while (i + 1 < len && buf[i] == '\r' && buf[i + 1] == '\n') i += 2;
    if (len - i <= HTTP_MAX_METHOD_LEN) return false;
    for (size_t n = 0; n <= HTTP_MAX_METHOD_LEN; n++) {
        if (!http_is_token_char((unsigned char)buf[i + n])) return false;
    }
    return true;
}

cwist_http_parse_error_t cwist_http_overflow_error(const char *buf, size_t len, size_t limit) {
    if (!buf) return CWIST_HTTP_PARSE_HEADER_OVERFLOW;
    size_t i = 0;
    while (i + 1 < len && buf[i] == '\r' && buf[i + 1] == '\n') i += 2;
    size_t end = len < i + limit ? len : i + limit;
    if (memchr(buf + i, '\n', end - i)) return CWIST_HTTP_PARSE_HEADER_OVERFLOW;
    return CWIST_HTTP_PARSE_URI_TOO_LONG;
}

static bool http_ipv4_is_valid(const char *s, size_t len) {
    size_t pos = 0;
    for (unsigned part = 0; part < 4; part++) {
        if (pos >= len || (part > 0 && s[pos++] != '.')) return false;
        size_t start = pos;
        unsigned value = 0;
        while (pos < len && s[pos] != '.') {
            unsigned char c = (unsigned char)s[pos];
            if (!isdigit(c) || pos - start == 3) return false;
            value = value * 10 + (unsigned)(c - '0');
            pos++;
        }
        if (pos == start || value > 255 || (pos - start > 1 && s[start] == '0')) return false;
    }
    return pos == len;
}

static bool http_ip_literal_is_valid(const char *s, size_t len) {
    if (!s || len == 0) return false;
    if (s[0] == 'v' || s[0] == 'V') {
        size_t pos = 1;
        while (pos < len && isxdigit((unsigned char)s[pos])) pos++;
        if (pos == 1 || pos >= len || s[pos++] != '.' || pos == len) return false;
        for (; pos < len; pos++) {
            unsigned char c = (unsigned char)s[pos];
            if (!isalnum(c) && c != '-' && c != '.' && c != '_' && c != '~' && c != ':' &&
                !strchr("!$&'()*+,;=", c))
                return false;
        }
        return true;
    }

    size_t pos = 0, groups = 0;
    bool compressed = false;
    if (len >= 2 && s[0] == ':' && s[1] == ':') {
        compressed = true;
        pos = 2;
        if (pos == len) return true;
    } else if (s[0] == ':') {
        return false;
    }
    while (pos < len) {
        if (groups >= 8) return false;
        size_t start = pos;
        while (pos < len && s[pos] != ':') pos++;
        size_t segment_len = pos - start;
        if (segment_len == 0) return false;
        if (memchr(s + start, '.', segment_len)) {
            if (pos != len || groups > 6 || !http_ipv4_is_valid(s + start, segment_len))
                return false;
            groups += 2;
            break;
        }
        if (segment_len > 4) return false;
        for (size_t i = start; i < pos; i++) {
            if (!isxdigit((unsigned char)s[i])) return false;
        }
        groups++;
        if (pos == len) break;
        if (pos + 1 < len && s[pos + 1] == ':') {
            if (compressed) return false;
            compressed = true;
            pos += 2;
            if (pos == len) break;
        } else {
            pos++;
            if (pos == len) return false;
        }
    }
    return compressed ? groups < 8 : groups == 8;
}

static bool http_host_is_valid(const char *host, size_t len) {
    if (!host || len == 0) return false;
    size_t pos = 0;
    if (host[0] == '[') {
        const char *close = memchr(host, ']', len);
        if (!close || !http_ip_literal_is_valid(host + 1, (size_t)(close - host - 1))) return false;
        pos = (size_t)(close - host) + 1;
    } else {
        while (pos < len && host[pos] != ':') {
            unsigned char c = (unsigned char)host[pos];
            if (isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~' || c == '!' ||
                c == '$' || c == '&' || c == '\'' || c == '(' || c == ')' || c == '*' || c == '+' ||
                c == ',' || c == ';' || c == '=') {
                pos++;
            } else if (c == '%' && pos + 2 < len && isxdigit((unsigned char)host[pos + 1]) &&
                       isxdigit((unsigned char)host[pos + 2])) {
                pos += 3;
            } else {
                return false;
            }
        }
        if (pos == 0) return false;
    }
    if (pos == len) return true;
    if (host[pos++] != ':') return false;
    /* RFC 3986 section 3.2.3: port = *DIGIT, so "host:" (an empty port) is
     * valid; section 6.2.3 treats it like the scheme's default port. */
    if (pos == len) return true;
    unsigned long port = 0;
    for (; pos < len; pos++) {
        unsigned char c = (unsigned char)host[pos];
        if (!isdigit(c) || port > 65535) return false;
        port = port * 10 + (unsigned long)(c - '0');
    }
    return port >= 1 && port <= 65535;
}

bool cwist_http_host_is_valid(const char *host, size_t len) {
    return http_host_is_valid(host, len);
}

static bool http_header_token_present(const char *value, size_t len, const char *wanted) {
    size_t wanted_len = strlen(wanted);
    size_t pos = 0;
    while (pos < len) {
        while (pos < len && (value[pos] == ' ' || value[pos] == '\t' || value[pos] == ',')) pos++;
        size_t start = pos;
        while (pos < len && value[pos] != ',') pos++;
        size_t end = pos;
        while (end > start && (value[end - 1] == ' ' || value[end - 1] == '\t')) end--;
        if (end - start == wanted_len && strncasecmp(value + start, wanted, wanted_len) == 0)
            return true;
    }
    return false;
}

static bool http_has_bare_lf(const char *buf, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (buf[i] == '\n' && (i == 0 || buf[i - 1] != '\r')) return true;
    }
    return false;
}

/**
 * @brief Validate the combined Transfer-Encoding header list (RFC 9112 section 6.1).
 * Headers are prepended during parsing, so the first TE node found is the
 * last one on the wire and carries the final coding.
 * @return 0 valid, 1 when the final coding is not chunked, 2 when an
 *         unsupported transfer coding is present.
 */
/* Empty Transfer-Encoding list elements tolerated across all TE fields. */
#define HTTP_TE_MAX_EMPTY_ELEMENTS 16

static int http_validate_transfer_encoding(cwist_http_header_node *headers) {
    size_t empty_elements = 0;
    bool seen = false;
    bool final_is_chunked = false;
    bool bad_coding = false;
    size_t chunked_count = 0;
    for (cwist_http_header_node *n = headers; n; n = n->next) {
        if (!n->key || !n->key->data || strcasecmp(n->key->data, "Transfer-Encoding") != 0)
            continue;
        const char *p = (n->value && n->value->data) ? n->value->data : "";
        bool any_token = false;
        bool last_chunked = false;
        while (*p) {
            while (*p == ' ' || *p == '\t') p++;
            const char *tok = p;
            while (*p && *p != ',') p++;
            const char *end = p;
            while (end > tok && (end[-1] == ' ' || end[-1] == '\t')) end--;
            if (end == tok) {
                /* RFC 9110 section 5.6.1.2: a recipient MUST parse and
                 * ignore a reasonable number of empty list elements. */
                if (++empty_elements > HTTP_TE_MAX_EMPTY_ELEMENTS) return 1;
            } else {
                any_token = true;
                /* A token with parameters (e.g. "chunked;x=1") is not chunked. */
                last_chunked = ((size_t)(end - tok) == 7 && strncasecmp(tok, "chunked", 7) == 0);
                if (last_chunked)
                    chunked_count++;
                else
                    bad_coding = true;
            }
            if (!*p) break;
            p++;
        }
        if (!seen) {
            final_is_chunked = any_token && last_chunked;
            seen = true;
        }
    }
    if (!seen) return 0;
    if (!final_is_chunked || chunked_count > 1) return 1;
    if (bad_coding) return 2;
    return 0;
}

/**
 * @brief Find the end of the request header block, skipping empty lines that
 *        precede the request-line (RFC 9112 section 2.2).
 * @return Pointer to the terminating CRLFCRLF, or NULL when it has not
 *         arrived yet.
 */
/* Request header fields accepted in one HTTP/1 header block (the same
 * default as Apache's LimitRequestFields). */
#define HTTP_MAX_REQUEST_HEADER_FIELDS 100

static const char *http_find_header_end(const char *buf, size_t len) {
    size_t start = 0;
    while (start + 1 < len && buf[start] == '\r' && buf[start + 1] == '\n') start += 2;
    if (start >= len) return NULL;
    return cwist_simd_find_crlfcrlf(buf + start, len - start);
}

/**
 * @brief http_find_header_end() resuming a search an earlier turn left off.
 *
 * @p lead holds where the leading empty lines ended and @p scanned how many
 * bytes were already searched; both are updated for the next call. The
 * bytes before @p scanned must be unchanged since that search.
 */
static const char *http_find_header_end_resume(const char *buf, size_t len, size_t *lead,
                                               size_t *scanned) {
    size_t start = *lead;
    while (start + 1 < len && buf[start] == '\r' && buf[start + 1] == '\n') start += 2;
    *lead = start;
    if (start >= len) return NULL;
    /* A terminator may straddle the old end: back up three bytes. */
    size_t from = *scanned > start + 3 ? *scanned - 3 : start;
    const char *end = cwist_simd_find_crlfcrlf(buf + from, len - from);
    *scanned = len;
    return end;
}

/* http_has_bare_lf() over [from, len); buf[from - 1] is still consulted. */
static bool http_has_bare_lf_from(const char *buf, size_t len, size_t from) {
    for (size_t i = from; i < len; i++) {
        if (buf[i] == '\n' && (i == 0 || buf[i - 1] != '\r')) return true;
    }
    return false;
}

static const char *http_find_crlf(const char *buf, size_t len) {
    size_t pos = 0;
    while (pos + 1 < len) {
        const char *cr = (const char *)memchr(buf + pos, '\r', len - pos - 1);
        if (!cr) return NULL;
        if (cr[1] == '\n') return cr;
        pos = (size_t)(cr - buf) + 1;
    }
    return NULL;
}

/**
 * @brief Parse one chunk-size line (hex digits plus optional chunk extensions).
 * @return 0 on success, -1 on syntax error, -2 when the size exceeds CWIST_HTTP_MAX_BODY_SIZE.
 */
static int http_parse_chunk_size(const char *line, size_t len, size_t *out_size) {
    size_t value = 0, pos = 0;
    bool overflow = false;
    while (pos < len && line[pos] != ';' && line[pos] != ' ' && line[pos] != '\t') {
        unsigned char c = (unsigned char)line[pos];
        unsigned int digit;
        if (c >= '0' && c <= '9')
            digit = c - '0';
        else if (c >= 'a' && c <= 'f')
            digit = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            digit = c - 'A' + 10;
        else
            return -1;
        if (overflow || value > (CWIST_HTTP_MAX_BODY_SIZE - digit) / 16)
            overflow = true;
        else
            value = value * 16 + digit;
        ++pos;
    }
    if (pos == 0) return -1;
    while (pos < len) {
        while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) pos++;
        if (pos >= len || line[pos++] != ';') return -1;
        while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) pos++;
        size_t name_start = pos;
        while (pos < len && http_is_token_char((unsigned char)line[pos])) pos++;
        if (pos == name_start) return -1;
        while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) pos++;
        if (pos < len && line[pos] == '=') {
            pos++;
            while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) pos++;
            if (pos < len && line[pos] == '"') {
                pos++;
                bool closed = false;
                while (pos < len) {
                    unsigned char c = (unsigned char)line[pos++];
                    if (c == '"') {
                        closed = true;
                        break;
                    }
                    if (c == '\\') {
                        if (pos >= len) return -1;
                        c = (unsigned char)line[pos++];
                    }
                    if ((c < 0x20 && c != '\t') || c == 0x7f) return -1;
                }
                if (!closed) return -1;
            } else {
                size_t value_start = pos;
                while (pos < len && http_is_token_char((unsigned char)line[pos])) pos++;
                if (pos == value_start) return -1;
            }
            while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) pos++;
        }
        if (pos < len && line[pos] != ';' && line[pos] != ' ' && line[pos] != '\t') return -1;
    }
    if (overflow) return -2;
    *out_size = value;
    return 0;
}

static bool http_trailer_line_is_valid(const char *line, size_t len) {
    if (!line || len == 0 || line[0] == ' ' || line[0] == '\t') return false;
    const char *colon = memchr(line, ':', len);
    if (!colon || colon == line) return false;
    for (const char *p = line; p < colon; p++) {
        if (!http_is_token_char((unsigned char)*p)) return false;
    }
    const char *value = colon + 1;
    const char *end = line + len;
    while (value < end && (*value == ' ' || *value == '\t')) value++;
    while (end > value && (end[-1] == ' ' || end[-1] == '\t')) end--;
    for (const char *p = value; p < end; p++) {
        unsigned char c = (unsigned char)*p;
        if ((c < 0x20 && c != '\t') || c == 0x7f) return false;
    }
    return true;
}

/**
 * @brief Append a decoded chunk to the body being assembled.
 *
 * cwist_sstring_append_len() reports a failed allocation on the JSON error
 * channel, where err_i8 stays 0, so the result is checked with
 * cwist_error_is_ok() and the error payload is released.
 */
static bool http_chunk_append(cwist_sstring *out, const char *data, size_t len) {
    cwist_error_t err = cwist_sstring_append_len(out, data, len);
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    return ok;
}

/**
 * @brief Decode a complete Transfer-Encoding: chunked body from an in-memory slice.
 * @return 0 on success, -1 on syntax/truncation/allocation error, -2 on body size overflow.
 */
static int http_decode_chunked_body_mem(const char *src, size_t src_len, cwist_sstring *out) {
    size_t pos = 0;
    while (1) {
        if (pos >= src_len) return -1;
        const char *crlf = http_find_crlf(src + pos, src_len - pos);
        if (!crlf) return -1;
        size_t line_len = (size_t)(crlf - (src + pos));
        size_t chunk_size = 0;
        int parse_rc = http_parse_chunk_size(src + pos, line_len, &chunk_size);
        if (parse_rc != 0) return parse_rc;
        pos += line_len + 2;

        if (chunk_size == 0) {
            size_t trailer_bytes = 0;
            for (;;) {
                if (src_len - pos < 2) return -1;
                if (src[pos] == '\r' && src[pos + 1] == '\n') {
                    return 0;
                }
                const char *tcrlf = http_find_crlf(src + pos, src_len - pos);
                if (!tcrlf) return -1;
                size_t tlen = (size_t)(tcrlf - (src + pos));
                if (!http_trailer_line_is_valid(src + pos, tlen)) return -1;
                trailer_bytes += tlen + 2;
                if (trailer_bytes > CWIST_HTTP_READ_BUFFER_SIZE) return -1;
                pos += tlen + 2;
            }
        }

        if (chunk_size > CWIST_HTTP_MAX_BODY_SIZE ||
            out->size > CWIST_HTTP_MAX_BODY_SIZE - chunk_size) {
            return -2;
        }
        if (src_len - pos < chunk_size + 2) return -1;
        if (src[pos + chunk_size] != '\r' || src[pos + chunk_size + 1] != '\n') return -1;
        if (!http_chunk_append(out, src + pos, chunk_size)) return -1;
        pos += chunk_size + 2;
    }
}

/**
 * @brief Internal helper to parse request when header_end is already known.
 * On NULL return, *err_out (when given) says whether the client deserves a
 * 4xx/5xx response or a quiet close (CWIST_HTTP_PARSE_EOF).
 */
static cwist_http_request *
cwist_http_parse_request_with_header_end(const char *raw_request, size_t raw_len,
                                         const char *header_end, bool headers_only,
                                         cwist_http_parse_error_t *err_out) {
    if (!raw_request || !header_end) return NULL;

    const char *absolute_authority = NULL;
    size_t absolute_authority_len = 0;
    const char *line_start = raw_request;
    /* RFC 9112 section 2.2: ignore empty lines received before the
     * request-line (clients may send a stray CRLF after a request body). */
    while (line_start + 1 < header_end && line_start[0] == '\r' && line_start[1] == '\n')
        line_start += 2;
    const char *line_end = cwist_simd_find_crlf(line_start, (size_t)(header_end - line_start + 2));
    if (!line_end || line_end > header_end) {
        if (err_out) *err_out = CWIST_HTTP_PARSE_MALFORMED;
        return NULL;
    }

    cwist_http_request *req = cwist_http_request_create();
    if (!req) {
        if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
        return NULL;
    }

    // Fast path for root GET / HTTP/1.1\r\n
    if (line_end - line_start == 14 && line_start[0] == 'G' && line_start[1] == 'E' &&
        line_start[2] == 'T' && line_start[3] == ' ' && line_start[4] == '/' &&
        line_start[5] == ' ' && line_start[6] == 'H' && line_start[7] == 'T' &&
        line_start[8] == 'T' && line_start[9] == 'P' && line_start[10] == '/' &&
        line_start[11] == '1' && line_start[12] == '.' && line_start[13] == '1') {
        req->method = CWIST_HTTP_GET;
        cwist_sstring_borrow(req->path, "/", 1);
        cwist_sstring_borrow(req->query, "", 0);
        cwist_sstring_borrow(req->version, "HTTP/1.1", 8);
        req->keep_alive = true;
    } else {
        // 1. Request Line (Optimized: SIMD space search)
        const char *sp1 = cwist_simd_find_char(line_start, (size_t)(line_end - line_start), ' ');
        if (!sp1 || sp1 > line_end) {
            cwist_http_request_destroy(req);
            if (err_out) *err_out = CWIST_HTTP_PARSE_MALFORMED;
            return NULL;
        }
        const char *sp2 = cwist_simd_find_char(sp1 + 1, (size_t)(line_end - (sp1 + 1)), ' ');
        if (!sp2 || sp2 > line_end) {
            cwist_http_request_destroy(req);
            if (err_out) *err_out = CWIST_HTTP_PARSE_MALFORMED;
            return NULL;
        }

        size_t method_len = (size_t)(sp1 - line_start);
        for (size_t i = 0; i < method_len; i++) {
            if (!http_is_token_char((unsigned char)line_start[i])) goto malformed_request;
        }
        req->method = cwist_http_string_to_method_len(line_start, method_len);

        const char *path_start = sp1 + 1;
        const char *path_end = sp2;
        size_t target_len = (size_t)(path_end - path_start);
        if (target_len == 0 || memchr(path_start, '#', target_len)) goto malformed_request;
        /* RFC 9112 section 3: an invalid request-line SHOULD get 400.
         * Octets above 0x7e and the backslash are outside the URI grammar
         * (RFC 3986 sections 2 and 3.3). Some servers read a backslash as
         * a path separator, and recipients differ on whether raw non-ASCII
         * octets are encoded, passed on or refused, so a request behind
         * the reverse proxy could be routed differently here and upstream.
         * Other printable octets outside the grammar ("|", "{", "^", ...)
         * are still accepted: common clients send them unencoded in
         * queries. A "%" must start a pct-encoded triplet (RFC 3986
         * section 2.1), as the HTTP/2 and HTTP/3 :path check requires. */
        for (size_t i = 0; i < target_len; i++) {
            unsigned char c = (unsigned char)path_start[i];
            if (c < 0x20 || c >= 0x7f || c == '\\') goto malformed_request;
            if (c == '%' && (i + 2 >= target_len || !isxdigit((unsigned char)path_start[i + 1]) ||
                             !isxdigit((unsigned char)path_start[i + 2])))
                goto malformed_request;
        }
        if (path_start[0] != '/' &&
            !(target_len == 1 && path_start[0] == '*' && req->method == CWIST_HTTP_OPTIONS) &&
            req->method != CWIST_HTTP_CONNECT) {
            const char *scheme = path_start;
            const char *scheme_end = NULL;
            for (size_t i = 0; i < target_len; i++) {
                if (path_start[i] == ':' && i + 2 < target_len && path_start[i + 1] == '/' &&
                    path_start[i + 2] == '/') {
                    scheme_end = path_start + i;
                    break;
                }
                unsigned char c = (unsigned char)path_start[i];
                if ((i == 0 && !isalpha(c)) ||
                    (i > 0 && !isalnum(c) && c != '+' && c != '-' && c != '.'))
                    goto malformed_request;
            }
            if (!scheme_end || scheme_end == scheme) goto malformed_request;
            absolute_authority = scheme_end + 3;
            const char *authority_end = absolute_authority;
            while (authority_end < path_end && *authority_end != '/' && *authority_end != '?')
                authority_end++;
            absolute_authority_len = (size_t)(authority_end - absolute_authority);
            if (!http_host_is_valid(absolute_authority, absolute_authority_len))
                goto malformed_request;
            path_start = authority_end;
        }

        if (req->method == CWIST_HTTP_CONNECT) {
            size_t authority_len = (size_t)(path_end - path_start);
            bool has_port = false;
            if (http_host_is_valid(path_start, authority_len)) {
                if (path_start[0] == '[') {
                    const char *close = memchr(path_start, ']', authority_len);
                    has_port = close && (size_t)(close - path_start) + 2 < authority_len &&
                               close[1] == ':';
                } else {
                    /* RFC 9110 section 9.3.6: CONNECT names the port; an
                     * empty one ("host:") is not enough here. */
                    const char *colon = memchr(path_start, ':', authority_len);
                    has_port = colon && colon + 1 < path_end;
                }
            }
            if (!has_port) goto malformed_request;
        }
        const char *query_sep =
            (const char *)memchr(path_start, '?', (size_t)(path_end - path_start));
        bool absolute_root = absolute_authority && path_start == path_end;
        if (query_sep) {
            bool absolute_query_root = absolute_authority && query_sep == path_start;
            cwist_http_priv_sstring_assign_arena(
                req->path, (cwist_arena_t *)req->arena, absolute_query_root ? "/" : path_start,
                absolute_query_root ? 1 : (size_t)(query_sep - path_start));
            cwist_http_priv_sstring_assign_arena(req->query, (cwist_arena_t *)req->arena, query_sep + 1,
                                            (size_t)(path_end - (query_sep + 1)));
            req->query_params = cwist_query_map_create_in_arena(req->arena);
            if (req->query_params) {
                /* Intended behavior (#753, #1590): any %00 in the query fails
                 * the whole request with 400, even in a parameter the handler
                 * never reads. Dropping or flagging only that pair would let
                 * this server and an upstream that receives the raw query
                 * (reverse proxy) disagree about what the request carries. */
                if (cwist_query_map_parse_checked(req->query_params, req->query->data) != 0) {
                    cwist_http_request_destroy(req);
                    if (err_out) *err_out = CWIST_HTTP_PARSE_MALFORMED;
                    return NULL;
                }
            }
        } else {
            cwist_http_priv_sstring_assign_arena(req->path, (cwist_arena_t *)req->arena,
                                            absolute_root ? "/" : path_start,
                                            absolute_root ? 1 : (size_t)(path_end - path_start));
            cwist_http_priv_sstring_assign_arena(req->query, (cwist_arena_t *)req->arena, "", 0);
        }

        size_t ver_len = (size_t)(line_end - (sp2 + 1));
        const char *ver_start = sp2 + 1;
        /* HTTP-version = "HTTP/" DIGIT "." DIGIT (RFC 9112 section 2.3). */
        bool version_syntax = ver_len == 8 && memcmp(ver_start, "HTTP/", 5) == 0 &&
                              ver_start[5] >= '0' && ver_start[5] <= '9' && ver_start[6] == '.' &&
                              ver_start[7] >= '0' && ver_start[7] <= '9';
        if (!version_syntax) {
            cwist_http_request_destroy(req);
            if (err_out) *err_out = CWIST_HTTP_PARSE_MALFORMED;
            return NULL;
        }
        if (ver_start[5] != '1') {
            cwist_http_request_destroy(req);
            if (err_out) *err_out = CWIST_HTTP_PARSE_VERSION_UNSUPPORTED;
            return NULL;
        }
        if (ver_start[7] == '0') {
            req->keep_alive = false;
            cwist_sstring_borrow(req->version, "HTTP/1.0", 8);
        } else {
            /* RFC 9110 section 2.5: a higher minor version is processed as
             * the highest one implemented, HTTP/1.1. */
            req->keep_alive = true;
            cwist_sstring_borrow(req->version, "HTTP/1.1", 8);
        }
    }

    // 2. Headers (SIMD colon and CRLF scanning + SWAR)
    /* RFC 9110/9112 validation state tracked during the single header pass. */
    bool has_host = false, host_dup = false, host_empty = false, host_bad = false;
    bool cl_seen = false, cl_bad = false;
    size_t cl_value = 0;
    bool te_seen = false;
    bool expect_100 = false, expect_bad = false;
    bool connection_close = false, connection_keep_alive = false;
    const char *ctype_value = NULL; /* first Content-Type value, in raw_request */
    size_t ctype_len = 0;
    const bool is_http11 = req->version->data && req->version->size == 8 &&
                           memcmp(req->version->data, "HTTP/1.1", 8) == 0;

    line_start = line_end + 2;
    size_t field_count = 0;
    while (line_start < header_end) {
        line_end = cwist_simd_find_crlf(line_start, (size_t)(header_end + 2 - line_start));
        if (!line_end || line_end == line_start) break;
        /* Every field is a list node every lookup walks: bound the count
         * and answer 431 (RFC 6585 section 5) past it (#1590). */
        if (++field_count > HTTP_MAX_REQUEST_HEADER_FIELDS) {
            cwist_http_request_destroy(req);
            if (err_out) *err_out = CWIST_HTTP_PARSE_HEADER_OVERFLOW;
            return NULL;
        }

        if (*line_start == ' ' || *line_start == '\t') goto malformed_request;
        const char *colon = cwist_simd_find_char(line_start, (size_t)(line_end - line_start), ':');
        if (!colon) goto malformed_request;
        if (colon) {
            size_t key_len = colon - line_start;
            bool valid_name = key_len > 0;
            for (size_t i = 0; i < key_len; i++) {
                if (!cwist_http_priv_tchar_lut[(unsigned char)line_start[i]]) {
                    valid_name = false;
                    break;
                }
            }
            if (!valid_name) goto malformed_request;
            const char *val_start = colon + 1;
            while (val_start < line_end && (*val_start == ' ' || *val_start == '\t')) val_start++;
            size_t val_len = line_end - val_start;
            /* RFC 9110 section 5.5: trailing OWS is not part of the value. */
            while (val_len > 0 && (val_start[val_len - 1] == ' ' || val_start[val_len - 1] == '\t'))
                val_len--;
            for (size_t i = 0; i < val_len; i++) {
                if (!cwist_http_priv_field_val_lut[(unsigned char)val_start[i]]) goto malformed_request;
            }

            cwist_error_t herr =
                cwist_http_priv_header_add_ex_len(&req->headers, (cwist_arena_t *)req->arena, line_start,
                                             key_len, val_start, val_len);
            bool header_ok = cwist_error_is_ok(&herr);
            cwist_error_dispose(&herr);
            if (!header_ok) {
                /* Out of memory: dropping the header could hide Host or
                 * Content-Length from the checks below, so give up quietly as
                 * cwist_http_request_create() failure does. */
                cwist_http_request_destroy(req);
                if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                return NULL;
            }

            char k0 = line_start[0];
            if (key_len == 10 && (k0 == 'C' || k0 == 'c')) {
                if (strncasecmp(line_start, "Connection", 10) == 0) {
                    if (http_header_token_present(val_start, val_len, "close"))
                        connection_close = true;
                    if (http_header_token_present(val_start, val_len, "keep-alive"))
                        connection_keep_alive = true;
                }
            } else if (key_len == 14 && (k0 == 'C' || k0 == 'c')) {
                if (strncasecmp(line_start, "Content-Length", 14) == 0) {
                    /* RFC 9112 section 6.3: strict digits-only parse; duplicate CL is
                     * idempotent only when every value matches. */
                    size_t vlen = val_len;
                    while (vlen > 0 && (val_start[vlen - 1] == ' ' || val_start[vlen - 1] == '\t'))
                        vlen--;
                    if (vlen == 0) {
                        cl_bad = true;
                    } else {
                        size_t len = 0;
                        bool valid = true;
                        for (size_t i = 0; i < vlen; i++) {
                            if (val_start[i] >= '0' && val_start[i] <= '9') {
                                if (len > (SIZE_MAX - 9) / 10) {
                                    valid = false;
                                    break;
                                }
                                len = len * 10 + (size_t)(val_start[i] - '0');
                            } else {
                                valid = false;
                                break;
                            }
                        }
                        if (!valid) {
                            cl_bad = true;
                        } else {
                            if (cl_seen && cl_value != len) cl_bad = true;
                            cl_seen = true;
                            cl_value = len;
                            req->content_length = len;
                        }
                    }
                }
            } else if (key_len == 12 && (k0 == 'C' || k0 == 'c')) {
                if (strncasecmp(line_start, "Content-Type", 12) == 0) {
                    /* RFC 9110 sections 5.3 and 8.3: Content-Type is a
                     * singleton field. Two lines with different values give
                     * the application, and any upstream the request is
                     * forwarded to, two ways to read the content; identical
                     * repeats are harmless and still accepted. */
                    if (ctype_value &&
                        (ctype_len != val_len || memcmp(ctype_value, val_start, val_len) != 0))
                        goto malformed_request;
                    ctype_value = val_start;
                    ctype_len = val_len;
                }
            } else if (key_len == 4 && (k0 == 'H' || k0 == 'h')) {
                if (strncasecmp(line_start, "Host", 4) == 0) {
                    if (has_host) host_dup = true;
                    has_host = true;
                    size_t vlen = val_len;
                    while (vlen > 0 && (val_start[vlen - 1] == ' ' || val_start[vlen - 1] == '\t'))
                        vlen--;
                    if (vlen == 0) {
                        host_empty = true;
                    } else if (!http_host_is_valid(val_start, vlen)) {
                        host_bad = true;
                    }
                }
            } else if (key_len == 17 && (k0 == 'T' || k0 == 't')) {
                if (strncasecmp(line_start, "Transfer-Encoding", 17) == 0) te_seen = true;
            } else if (key_len == 6 && (k0 == 'E' || k0 == 'e')) {
                if (strncasecmp(line_start, "Expect", 6) == 0) {
                    /* RFC 9110 section 10.1.1: only the 100-continue expectation is
                     * supported; record it here so the receive paths need no
                     * second header walk. */
                    size_t vlen = val_len;
                    while (vlen > 0 && (val_start[vlen - 1] == ' ' || val_start[vlen - 1] == '\t'))
                        vlen--;
                    if (vlen == 12 && strncasecmp(val_start, "100-continue", 12) == 0) {
                        expect_100 = true;
                    } else {
                        expect_bad = true;
                    }
                }
            }
        }
        line_start = line_end + 2;
    }

    /* RFC 9112 section 3.2: HTTP/1.1 requests must carry exactly one valid Host.
     * An empty value is valid syntax (uri-host may be an empty reg-name); it
     * is refused for origin-form, which then has no authority, but with an
     * absolute-form target section 3.2.2 has the server ignore Host and use
     * the target's authority instead. */
    if ((is_http11 && !has_host) ||
        (has_host && (host_dup || (host_empty && !absolute_authority) || host_bad)))
        goto malformed_request;
    if (cl_bad) goto malformed_request;
    if (cl_seen && cl_value > CWIST_HTTP_MAX_BODY_SIZE) {
        cwist_http_request_destroy(req);
        if (err_out) *err_out = CWIST_HTTP_PARSE_BODY_TOO_LARGE;
        return NULL;
    }
    if (connection_close) {
        req->keep_alive = false;
    } else if (connection_keep_alive) {
        req->keep_alive = true;
    }
    if (te_seen) {
        /* RFC 9112 section 6.3: TE and CL together are a request-smuggling vector. */
        if (cl_seen || !is_http11) goto malformed_request;
        int tev = http_validate_transfer_encoding(req->headers);
        if (tev != 0) {
            cwist_http_request_destroy(req);
            if (err_out)
                *err_out =
                    (tev == 1) ? CWIST_HTTP_PARSE_MALFORMED : CWIST_HTTP_PARSE_TE_UNSUPPORTED;
            return NULL;
        }
    }
    /* RFC 9110 section 10.1.1: only the 100-continue expectation is supported. */
    if (expect_bad) {
        cwist_http_request_destroy(req);
        if (err_out) *err_out = CWIST_HTTP_PARSE_EXPECT_FAILED;
        return NULL;
    }
    req->te_chunked_seen = te_seen;
    /* RFC 9110 section 10.1.1: a 100-continue expectation in an HTTP/1.0
     * request is ignored, and section 15.2 forbids 1xx to HTTP/1.0 clients. */
    req->expect_100_seen = expect_100 && is_http11;
    if (absolute_authority) {
        /* RFC 9112 section 3.2.2: the target authority replaces Host, and
         * stands in for it when an HTTP/1.0 request sent none. */
        bool host_set = false;
        for (cwist_http_header_node *n = req->headers; n; n = n->next) {
            if (n->key && n->key->data && strcasecmp(n->key->data, "Host") == 0) {
                bool assign_ok = false;
                if (n->value) {
                    cwist_error_t herr = cwist_http_priv_sstring_assign_arena(
                        n->value, (cwist_arena_t *)req->arena,
                        absolute_authority, absolute_authority_len);
                    assign_ok = cwist_error_is_ok(&herr);
                    cwist_error_dispose(&herr);
                }
                if (!assign_ok) {
                    cwist_http_request_destroy(req);
                    if (err_out) *err_out = CWIST_HTTP_PARSE_MALFORMED;
                    return NULL;
                }
                host_set = true;
                break;
            }
        }
        if (!host_set) {
            cwist_error_t herr =
                cwist_http_priv_header_add_ex_len(&req->headers, (cwist_arena_t *)req->arena, "Host", 4,
                                             absolute_authority, absolute_authority_len);
            bool header_ok = cwist_error_is_ok(&herr);
            cwist_error_dispose(&herr);
            if (!header_ok) {
                cwist_http_request_destroy(req);
                if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                return NULL;
            }
        }
    }

    if (!headers_only) {
        const char *body_start = header_end + 4;
        size_t available = raw_len - (size_t)(body_start - raw_request);
        if (te_seen) {
            int crc = http_decode_chunked_body_mem(body_start, available, req->body);
            if (crc != 0) {
                cwist_http_request_destroy(req);
                if (err_out)
                    *err_out = (crc == -2) ? CWIST_HTTP_PARSE_BODY_TOO_LARGE
                                           : CWIST_HTTP_PARSE_MALFORMED;
                return NULL;
            }
            req->content_length = req->body->size;
        } else if (cl_seen) {
            if (req->content_length > CWIST_HTTP_MAX_BODY_SIZE) {
                cwist_http_request_destroy(req);
                if (err_out) *err_out = CWIST_HTTP_PARSE_BODY_TOO_LARGE;
                return NULL;
            }
            if (available < req->content_length) {
                cwist_http_request_destroy(req);
                if (err_out) *err_out = CWIST_HTTP_PARSE_MALFORMED;
                return NULL;
            }
            if (req->content_length > 0) {
                cwist_error_t berr = cwist_http_priv_sstring_assign_arena(
                    req->body, (cwist_arena_t *)req->arena, body_start, req->content_length);
                bool ok = cwist_error_is_ok(&berr);
                cwist_error_dispose(&berr);
                if (!ok) {
                    cwist_http_request_destroy(req);
                    if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                    return NULL;
                }
            }
        } else if (available > 0) {
            if (available > CWIST_HTTP_MAX_BODY_SIZE) {
                cwist_http_request_destroy(req);
                if (err_out) *err_out = CWIST_HTTP_PARSE_BODY_TOO_LARGE;
                return NULL;
            }
            cwist_error_t berr = cwist_http_priv_sstring_assign_arena(
                req->body, (cwist_arena_t *)req->arena, body_start, available);
            bool ok = cwist_error_is_ok(&berr);
            cwist_error_dispose(&berr);
            if (!ok) {
                cwist_http_request_destroy(req);
                if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                return NULL;
            }
        }
    }

    if (err_out) *err_out = CWIST_HTTP_PARSE_OK;
    return req;

malformed_request:
    cwist_http_request_destroy(req);
    if (err_out) *err_out = CWIST_HTTP_PARSE_MALFORMED;
    return NULL;
}

/**
 * @brief Parse a NUL-terminated raw HTTP request buffer.
 * @return Parsed request, or NULL when no header terminator exists.
 */
cwist_http_request *cwist_http_parse_request(const char *raw_request) {
    if (!raw_request) return NULL;
    size_t raw_len = strlen(raw_request);
    const char *header_end = http_find_header_end(raw_request, raw_len);
    if (!header_end) return NULL;
    return cwist_http_parse_request_with_header_end(raw_request, raw_len, header_end, false, NULL);
}

/**
 * @brief Parse a raw HTTP request buffer with an explicit length.
 * @return Parsed request, or NULL when no header terminator exists.
 */
cwist_http_request *cwist_http_parse_request_len(const char *buf, size_t len) {
    if (!buf || len == 0) return NULL;
    const char *header_end = http_find_header_end(buf, len);
    if (!header_end) return NULL;
    return cwist_http_parse_request_with_header_end(buf, len, header_end, false, NULL);
}

cwist_http_request *cwist_http_parse_request_block(const char *buf, size_t header_len,
                                                   const char *header_end,
                                                   cwist_http_parse_error_t *err_out) {
    return cwist_http_parse_request_with_header_end(buf, header_len, header_end, true, err_out);
}

/**
 * @brief Serialize a full response (headers + body) into a heap buffer.
 *
 * Streaming responses are auto-finalized so the chunked terminator is
 * present even when the handler skipped cwist_http_response_stream_end().
 * @return 0 with @p out and @p out_len set, or -1 (invalid input, a file-stream
 *         body whose status permits content, or allocation failure).
 */

#ifndef CWIST_PLATFORM_NO_SOCKETS /* socket receive (blocking and reactor) */
/**
 * @brief Blocking read and reassembly of a chunked transfer-encoded body.
 *
 * Consumes the chunked message from buf (recv/poll as needed), compacts the
 * leftover bytes to the buffer head, and appends decoded chunks to @p out.
 * @return 0 on success, -1 on malformed framing, overflow, or I/O error.
 */
static long http_monotonic_elapsed_ms(const struct timespec *since) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - since->tv_sec) * 1000L + (now.tv_nsec - since->tv_nsec) / 1000000L;
}

#define HTTP_BODY_PROGRESS_MIN 4096u

#if defined(MSG_DONTWAIT)
#define HTTP_RECV_NB_FLAG MSG_DONTWAIT
#else
#define HTTP_RECV_NB_FLAG 0
#endif

typedef struct {
    struct timespec window_start;
    size_t window_bytes;
} http_body_progress_t;

static void http_body_progress_init(http_body_progress_t *p) {
    clock_gettime(CLOCK_MONOTONIC, &p->window_start);
    p->window_bytes = 0;
}

static long http_body_progress_remaining_ms(const http_body_progress_t *p) {
    return (long)CWIST_HTTP_BODY_IDLE_TIMEOUT_MS - http_monotonic_elapsed_ms(&p->window_start);
}

static void http_body_progress_note(http_body_progress_t *p, size_t bytes) {
    p->window_bytes += bytes;
    if (p->window_bytes >= HTTP_BODY_PROGRESS_MIN) {
        clock_gettime(CLOCK_MONOTONIC, &p->window_start);
        p->window_bytes = 0;
    }
}

static ssize_t http_chunked_fd_read(void *ctx, char *dst, size_t cap, int timeout_ms) {
    int client_fd = *(const int *)ctx;
    for (;;) {
        ssize_t bytes = recv(client_fd, dst, cap, HTTP_RECV_NB_FLAG);
        if (bytes < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd = {.fd = client_fd, .events = POLLIN};
                int ret = poll(&pfd, 1, timeout_ms);
                if (ret <= 0) return -1;
                continue;
            }
            if (errno == EINTR) continue;
            return -1;
        }
        return bytes;
    }
}

static int http_chunked_fill_buf(cwist_http_chunk_read_fn read_fn, void *ctx, char *buf,
                                 size_t *avail, size_t buf_cap, size_t *offset,
                                 http_body_progress_t *progress) {
    if (*offset > 0) {
        size_t left = *avail - *offset;
        if (left > 0) memmove(buf, buf + *offset, left);
        *avail = left;
        *offset = 0;
        buf[*avail] = '\0';
    }
    if (*avail >= buf_cap - 1) return -1;
    long idle_left = http_body_progress_remaining_ms(progress);
    if (idle_left <= 0) return -1;
    int wait_ms = idle_left < (long)CWIST_HTTP_TIMEOUT_MS ? (int)idle_left : CWIST_HTTP_TIMEOUT_MS;
    ssize_t bytes = read_fn(ctx, buf + *avail, buf_cap - 1 - *avail, wait_ms);
    if (bytes <= 0) return -1;
    *avail += (size_t)bytes;
    buf[*avail] = '\0';
    http_body_progress_note(progress, (size_t)bytes);
    return 0;
}

int cwist_http_read_chunked_body_with(cwist_http_chunk_read_fn read_fn, void *ctx, char *buf,
                                      size_t *avail, size_t buf_cap, cwist_sstring *out) {
    if (!read_fn || !buf || !avail || buf_cap < 4 || !out) return -1;
    size_t offset = 0;
    http_body_progress_t progress;
    http_body_progress_init(&progress);

    while (1) {
        char *crlf = memmem(buf + offset, *avail - offset, "\r\n", 2);
        while (!crlf) {
            if (http_chunked_fill_buf(read_fn, ctx, buf, avail, buf_cap, &offset, &progress) != 0)
                return -1;
            crlf = memmem(buf + offset, *avail - offset, "\r\n", 2);
        }

        size_t line_len = (size_t)(crlf - (buf + offset)) + 2;
        size_t chunk_size = 0;
        /* Strict hexadecimal parsing prevents accepting contaminated framing
         * such as `4junk` or signed/overflowed chunk lengths. */
        int parse_rc = http_parse_chunk_size(buf + offset, line_len - 2, &chunk_size);
        if (parse_rc != 0) return parse_rc;
        offset += line_len;

        if (chunk_size == 0) {
            /* #1590: like the async reader (#1516), the trailer section is
             * held to the request header limit; fill_buf compacts consumed
             * lines away, so the buffer size alone never bounds it. */
            size_t trailer_bytes = 0;
            for (;;) {
                char *trailer_crlf = NULL;
                if (*avail - offset >= 2) {
                    if (buf[offset] == '\r' && buf[offset + 1] == '\n') {
                        offset += 2;
                        break;
                    }
                    trailer_crlf = memmem(buf + offset, *avail - offset, "\r\n", 2);
                }
                if (!trailer_crlf) {
                    if (http_chunked_fill_buf(read_fn, ctx, buf, avail, buf_cap, &offset,
                                              &progress) != 0)
                        return -1;
                    continue;
                }
                size_t trailer_len = (size_t)(trailer_crlf - (buf + offset));
                if (!http_trailer_line_is_valid(buf + offset, trailer_len)) return -1;
                trailer_bytes += trailer_len + 2;
                if (trailer_bytes > CWIST_HTTP_READ_BUFFER_SIZE) return -1;
                offset = (size_t)(trailer_crlf - buf) + 2;
            }
            break;
        }

        if (chunk_size > CWIST_HTTP_MAX_BODY_SIZE ||
            out->size + chunk_size > CWIST_HTTP_MAX_BODY_SIZE)
            return -2;

        /* Stream chunk payload directly into `out` so chunks >= buf_cap - 1 succeed. */
        size_t rem = chunk_size;
        while (rem > 0) {
            size_t have = *avail - offset;
            if (have == 0) {
                if (http_chunked_fill_buf(read_fn, ctx, buf, avail, buf_cap, &offset, &progress) !=
                    0)
                    return -1;
                have = *avail - offset;
            }
            size_t take = have < rem ? have : rem;
            if (!http_chunk_append(out, buf + offset, take)) return -1;
            offset += take;
            rem -= take;
        }

        while (*avail - offset < 2) {
            if (http_chunked_fill_buf(read_fn, ctx, buf, avail, buf_cap, &offset, &progress) != 0)
                return -1;
        }
        if (buf[offset] != '\r' || buf[offset + 1] != '\n') return -1;
        offset += 2;
    }

    size_t leftover = *avail - offset;
    if (leftover > 0) {
        memmove(buf, buf + offset, leftover);
    }
    *avail = leftover;
    return 0;
}

static int http_read_chunked_body(int client_fd, char *buf, size_t *avail, size_t buf_cap,
                                  cwist_sstring *out) {
    return cwist_http_read_chunked_body_with(http_chunked_fd_read, &client_fd, buf, avail, buf_cap,
                                             out);
}

/**
 * @brief Blocking read of one full request from a classic-pool connection.
 *
 * Bounds the header read by CWIST_HTTP_HEADERS_TIMEOUT_MS, answers a
 * validated Expect: 100-continue, then completes the body per Content-Length
 * or chunked framing. Leftover pipelined bytes are compacted into read_buf
 * and *buf_len is updated.
 * @return Parsed request, or NULL with *err_out set (defaults to
 *         CWIST_HTTP_PARSE_EOF).
 */
cwist_http_request *cwist_http_receive_request(int client_fd, char *read_buf, size_t buf_size,
                                               size_t *buf_len, cwist_http_parse_error_t *err_out) {
    if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
    size_t total_received = *buf_len;
    char *header_end = NULL;

    // 1. Read until headers are complete. The classic pool serves this
    // socket blocking, so a client dribbling the header byte-by-byte would
    // hold the thread forever; bound the whole header read by
    // CWIST_HTTP_HEADERS_TIMEOUT_MS (same budget the TLS path enforces).
    struct timespec header_start;
    clock_gettime(CLOCK_MONOTONIC, &header_start);
    while (!(header_end = (char *)http_find_header_end(read_buf, total_received))) {
        if (http_has_bare_lf(read_buf, total_received)) {
            if (err_out) *err_out = CWIST_HTTP_PARSE_MALFORMED;
            return NULL;
        }
        /* RFC 9112 section 3: a method longer than any implemented gets
         * 501, without first reading up to the header limit. */
        if (cwist_http_method_overlong(read_buf, total_received)) {
            if (err_out) *err_out = CWIST_HTTP_PARSE_METHOD_NOT_IMPLEMENTED;
            return NULL;
        }
        if (total_received >= buf_size - 1) {
            /* Fat Cookie/Authorization combinations can legitimately push a
             * header block past the read buffer; without this trail the drop
             * is indistinguishable from a client vanish. */
            cwist_metric_inc(cwist_metrics_registry(), CWIST_METRIC_HTTP_HEADER_OVERFLOW);
            CWIST_LOG_WARN("[http] dropping connection: headers exceed %zu-byte read buffer",
                           buf_size);
            if (err_out)
                *err_out = cwist_http_overflow_error(read_buf, total_received, buf_size - 1);
            return NULL;
        }

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed_ms = (now.tv_sec - header_start.tv_sec) * 1000L +
                          (now.tv_nsec - header_start.tv_nsec) / 1000000L;
        long remaining_ms = (long)CWIST_HTTP_HEADERS_TIMEOUT_MS - elapsed_ms;
        if (remaining_ms <= 0) {
            CWIST_LOG_WARN("[http] dropping connection: header read exceeded %d ms",
                           CWIST_HTTP_HEADERS_TIMEOUT_MS);
            if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
            return NULL;
        }
        /* Nothing of the next request yet: the connection is idle, and a
         * shutting-down pool closes it instead of waiting. */
        const bool idle = total_received == 0;
        if (idle && !cwist_http_live_idle_enter()) return NULL;
        struct pollfd pfd = {.fd = client_fd, .events = POLLIN};
        int pr = poll(&pfd, 1, (int)(remaining_ms > 1000 ? 1000 : remaining_ms));
        if (pr <= 0) {
            if (pr < 0 && errno == EINTR) continue;
            if (pr < 0) {
                if (idle) cwist_http_live_idle_leave();
                return NULL;
            }
            continue; /* timeout slice expired; re-check the budget */
        }
        if (pfd.revents & (POLLERR | POLLNVAL)) {
            if (idle) cwist_http_live_idle_leave();
            return NULL;
        }

        ssize_t bytes = recv(client_fd, read_buf + total_received,
                             buf_size - 1 - total_received, HTTP_RECV_NB_FLAG);
        if (idle) cwist_http_live_idle_leave();
        if (bytes <= 0) {
            if (bytes < 0 && errno == EINTR) continue;
            if (bytes < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            return NULL;
        }
        total_received += (size_t)bytes;
        read_buf[total_received] = '\0';
    }

    /* Like the nonblocking receiver, parse only this header block. Framing
     * below owns body assembly; subsequent pipelined requests are not a body. */
    size_t header_len = (size_t)(header_end + 4 - read_buf);
    cwist_http_request *req =
        cwist_http_parse_request_with_header_end(read_buf, header_len, header_end, true, err_out);
    if (!req) return NULL;

    size_t body_received = total_received - header_len;

    /* RFC 9110 section 10.1.1: the parser already validated that any Expect value is
     * exactly "100-continue"; answer it before waiting on the body. Flags were
     * recorded during the header pass — no second walk needed. */
    if (cwist_http_expect_continue_due(req, body_received)) cwist_http_priv_send_100_continue(client_fd);

    // 2. Read body based on Content-Length or Transfer-Encoding
    if (req->content_length > 0) {
        if (req->content_length > CWIST_HTTP_MAX_BODY_SIZE) {
            cwist_http_request_destroy(req);
            if (err_out) *err_out = CWIST_HTTP_PARSE_BODY_TOO_LARGE;
            return NULL;
        }

        // Allocate body
        char *body = cwist_alloc(req->content_length + 1);
        if (!body) {
            cwist_http_request_destroy(req);
            if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
            return NULL;
        }

        size_t to_copy = (body_received < (size_t)req->content_length)
                             ? body_received
                             : (size_t)req->content_length;
        memcpy(body, header_end + 4, to_copy);
        size_t current_body_len = to_copy;

        http_body_progress_t progress;
        http_body_progress_init(&progress);

        while (current_body_len < (size_t)req->content_length) {
            long idle_left = http_body_progress_remaining_ms(&progress);
            if (idle_left <= 0) {
                cwist_free(body);
                cwist_http_request_destroy(req);
                return NULL;
            }
            ssize_t bytes = recv(client_fd, body + current_body_len,
                                 (size_t)req->content_length - current_body_len, HTTP_RECV_NB_FLAG);
            if (bytes < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    int wait_ms = idle_left < (long)CWIST_HTTP_TIMEOUT_MS ? (int)idle_left
                                                                          : CWIST_HTTP_TIMEOUT_MS;
                    struct pollfd pfd = {.fd = client_fd, .events = POLLIN};
                    int ret = poll(&pfd, 1, wait_ms);
                    if (ret <= 0) {
                        cwist_free(body);
                        cwist_http_request_destroy(req);
                        return NULL;
                    }
                    continue;
                }
                if (errno == EINTR) continue;
                cwist_free(body);
                cwist_http_request_destroy(req);
                return NULL;
            }
            if (bytes == 0) {
                cwist_free(body);
                cwist_http_request_destroy(req);
                return NULL;
            }
            current_body_len += (size_t)bytes;
            http_body_progress_note(&progress, (size_t)bytes);
        }
        body[req->content_length] = '\0';
        /* Adopt the filled buffer: one allocation, zero copies. The partial
         * body the parser staged in the arena is simply superseded. */
        cwist_sstring_adopt_len(req->body, body, (size_t)req->content_length);

        // Calculate leftovers
        if (body_received > (size_t)req->content_length) {
            size_t leftover_len = body_received - (size_t)req->content_length;
            memmove(read_buf, header_end + 4 + req->content_length, leftover_len);
            *buf_len = leftover_len;
        } else {
            *buf_len = 0;
        }
    } else {
        /* A surviving Transfer-Encoding header was validated by the parser as
         * chunked-only with chunked final, so presence alone selects framing. */
        if (req->te_chunked_seen) {
            if (body_received > 0) {
                memmove(read_buf, header_end + 4, body_received);
            }
            *buf_len = body_received;
            read_buf[*buf_len] = '\0';

            cwist_sstring *chunked = cwist_sstring_create();
            if (!chunked) {
                cwist_http_request_destroy(req);
                return NULL;
            }
            int chunk_rc = http_read_chunked_body(client_fd, read_buf, buf_len, buf_size, chunked);
            if (chunk_rc != 0) {
                cwist_sstring_destroy(chunked);
                cwist_http_request_destroy(req);
                if (err_out)
                    *err_out = chunk_rc == -2 ? CWIST_HTTP_PARSE_BODY_TOO_LARGE
                                              : CWIST_HTTP_PARSE_MALFORMED;
                return NULL;
            }
            /* Move the assembled buffer into the request body instead of
             * copying it a second time. */
            char *chunked_data = chunked->data;
            size_t chunked_len = chunked->size;
            chunked->data = NULL;
            chunked->size = 0;
            cwist_sstring_destroy(chunked);
            cwist_sstring_adopt_len(req->body, chunked_data, chunked_len);
        } else {
            // No body, leftovers are everything after headers
            if (body_received > 0) {
                memmove(read_buf, header_end + 4, body_received);
                *buf_len = body_received;
            } else {
                *buf_len = 0;
            }
        }
    }
    read_buf[*buf_len] = '\0';

    if (err_out) *err_out = CWIST_HTTP_PARSE_OK;
    return req;
}

/* --- Non-blocking request assembly for the async (C1M) path --------------- */

#define CWIST_ASYNC_STASH_MAX (CWIST_HTTP_READ_BUFFER_SIZE + CWIST_HTTP_MAX_BODY_SIZE)

/* Bodies at least this large transfer stash-buffer ownership to the request
 * (zero-copy region view) instead of being copied out. Below the threshold
 * the copy is cheaper than allocating the connection a fresh stash. */
#define CWIST_HTTP_BODY_ZC_MIN (16 * 1024)

/** Grow the recv stash.  Returns false when the hard cap is reached. */
bool cwist_http_priv_async_stash_grow(cwist_http_async_conn_t *conn, size_t need) {
    /* RX-uring invariant: the stash buffer must not move while a non-pbuf RECV
     * SQE references it.  Provided-buffer multishot SQEs read into the reactor
     * buffer ring, never conn->rbuf, so growing conn->rbuf during multishot is
     * safe. */
    if (conn->rx_recv_inflight && !HTTP_CONN_PBUF_IS_MULTISHOT(conn)) return false;
    if (need > CWIST_ASYNC_STASH_MAX) return false;
    if (conn->cap >= need) return true;
    /* Doubling base: a virgin stash starts at the protocol's idle floor,
     * not CWIST_HTTP_READ_BUFFER_SIZE. Above the floor the doubling ladder
     * is unchanged: need 16 KiB on a virgin stash ends at the same 16 KiB
     * cap as before. */
    size_t cap = conn->cap
                     ? conn->cap
                     : (conn->https_conn ? CWIST_ASYNC_TLS_STASH_IDLE : CWIST_ASYNC_STASH_IDLE);
    while (cap < need) {
        if (cap > CWIST_ASYNC_STASH_MAX / 2) {
            cap = CWIST_ASYNC_STASH_MAX;
            break;
        }
        cap *= 2;
    }
    if (cap > CWIST_ASYNC_STASH_MAX) cap = CWIST_ASYNC_STASH_MAX;
    if (HTTP_CONN_PBUF_IS_BORROWED(conn)) {
        char *nb = cwist_alloc(cap);
        if (!nb) return false;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
        if (conn->len > 0) {
            memcpy(nb, conn->rbuf, conn->len + 1);
        } else {
            nb[0] = '\0';
        }
        conn->rbuf = nb;
        conn->cap = cap;
        HTTP_CONN_PBUF_CLR_BORROWED(conn);
        conn->stash_grown_sec = cwist_fast_monotonic_sec();
        return true;
    }
    if (cap == conn->cap) return false;
    char *nb = cwist_realloc(conn->rbuf, cap);
    if (!nb) return false;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
    conn->rbuf = nb;
    conn->cap = cap;
    /* Hysteresis anchor for the idle shrink: capacity was just needed. */
    conn->stash_grown_sec = cwist_fast_monotonic_sec();
    return true;
}

/**
 * @brief Drain the socket into the connection stash.
 * Stops at EAGAIN, and also after a short read: poll is level-triggered, so
 * if bytes remain after a short recv the one-shot re-arm fires again
 * immediately.  This skips the guaranteed-EAGAIN second recv that otherwise
 * costs one wasted syscall per request on non-pipelined keep-alive traffic.
 * @return 0 on data, EAGAIN, or EOF (recorded in peer_eof); -1 on fatal error.
 */
int cwist_http_async_conn_fill(cwist_http_async_conn_t *conn) {
    if (conn->peer_eof) return 0;
    if (conn->rx_recv_inflight || conn->rx_data_ready) {
        /* RX-uring path: the in-flight RECV SQE owns the socket read (never
         * recv() on top of it), and a completed RECV already staged its bytes
         * (or recorded EOF) into the stash.  Nothing to drain here. */
        conn->rx_data_ready = false;
        return 0;
    }
#ifndef CWIST_PLATFORM_NO_PROC
    if (conn->https_conn) {
        cwist_https_connection *https = (cwist_https_connection *)conn->https_conn;
        for (;;) {
            /* #1515: no terminator yet and the header block has reached the
             * read-buffer limit: stop instead of growing toward
             * CWIST_ASYNC_STASH_MAX; the receive answers 431. */
            if (conn->len >= CWIST_HTTP_READ_BUFFER_SIZE - 1 &&
                !http_find_header_end(conn->rbuf, conn->len)) {
                return 0;
            }
            if (conn->len + 1 >= conn->cap && !cwist_http_priv_async_stash_grow(conn, conn->len + 4096)) {
                return -1;
            }
            size_t avail = conn->cap - 1 - conn->len;
            int chunk = avail > 16384 ? 16384 : (int)avail;
            ERR_clear_error();
            int n = SSL_read(https->ssl, conn->rbuf + conn->len, chunk);
            if (n > 0) {
                conn->len += (size_t)n;
                conn->rbuf[conn->len] = '\0';
                conn->virgin = false;
                conn->tls_wait = 0;
                if ((size_t)n < avail && cwist_http_priv_async_tls_pending(https) == 0) return 0;
                continue;
            }
            int ssl_err = SSL_get_error(https->ssl, n);
            if (ssl_err == SSL_ERROR_WANT_READ || ssl_err == SSL_ERROR_WANT_WRITE) {
                conn->tls_wait = ssl_err == SSL_ERROR_WANT_WRITE ? 1 : 0;
                return 0;
            }
            if (ssl_err == SSL_ERROR_ZERO_RETURN) {
                conn->peer_eof = true;
                return 0;
            }
            return -1;
        }
    }
#endif
    for (;;) {
        /* #1515: same header-limit stop as the TLS fill above. */
        if (conn->len >= CWIST_HTTP_READ_BUFFER_SIZE - 1 &&
            !http_find_header_end(conn->rbuf, conn->len)) {
            return 0;
        }
        if (conn->len + 1 >= conn->cap && !cwist_http_priv_async_stash_grow(conn, conn->len + 4096)) {
            return -1;
        }
        size_t avail = conn->cap - 1 - conn->len;
        ssize_t n = recv(conn->fd, conn->rbuf + conn->len, avail, 0);
        if (n > 0) {
            conn->len += (size_t)n;
            conn->rbuf[conn->len] = '\0';
            conn->virgin = false;
            if ((size_t)n < avail) return 0; /* short read: drained for now */
            continue;
        }
        if (n == 0) {
            /* A half-close does not discard already buffered requests. */
            conn->peer_eof = true;
            return 0;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        return -1;
    }
}

/**
 * @brief Try to assemble one complete request from the stash without any
 * blocking IO.  On CWIST_RECV_OK the consumed bytes are removed from the
 * stash and *out holds a fully parsed request.
 *
 * Incomplete requests keep their progress in a per-connection side state:
 * the parsed header block (#1517), the header budget start (#1520) and the
 * chunked decoder position (#1516), so a trickle cannot re-parse, re-scan
 * or extend a request forever.
 */
#define HTTP_NB_CHUNK_LINE_MAX 4096u

cwist_recv_status_t cwist_http_receive_request_nb(cwist_http_async_conn_t *conn,
                                                  cwist_http_request **out,
                                                  cwist_http_parse_error_t *err_out) {
    *out = NULL;
    if (err_out) *err_out = CWIST_HTTP_PARSE_OK;
    if (!conn->rbuf || conn->len == 0) return CWIST_RECV_NEED_MORE;

    uint32_t now_sec = 0; /* coarse clock, read only when a deadline needs it */
    cwist_http_priv_nb_state_t *st = cwist_http_priv_nb_state_take(conn);
    cwist_http_request *req = NULL;
    size_t header_len = 0;

    if (st && st->req) {
        /* #1517: the header block was parsed on an earlier turn.  This stash
         * prefix is body bytes only; the parsed request must not be rebuilt
         * from bytes the test/app may overwrite or that compaction moves. */
        req = st->req;
        header_len = st->header_len;
    } else {
        /* #1520: an unfinished header block has one total budget from its
         * first byte, so a byte-by-byte trickle cannot hold the connection. */
        if (st) {
            now_sec = cwist_fast_monotonic_sec();
            if (now_sec - st->start_sec > CWIST_HTTP_HEADERS_TIMEOUT_MS / 1000u)
                return cwist_http_priv_nb_receive_timeout(conn, st, err_out);
        }

        /* #1590: resume the search where the last turn stopped, so a head
         * that trickles in costs one pass over its bytes, not one per read. */
        size_t lead = st ? st->hdr_lead : 0;
        size_t scanned = st ? st->hdr_scanned : 0;
        size_t lf_from = scanned;
        char *header_end =
            (char *)http_find_header_end_resume(conn->rbuf, conn->len, &lead, &scanned);
        if (!header_end) {
            if (http_has_bare_lf_from(conn->rbuf, conn->len, lf_from)) {
                if (st) cwist_http_priv_nb_state_free(st);
                if (err_out) *err_out = CWIST_HTTP_PARSE_MALFORMED;
                return CWIST_RECV_FATAL;
            }
            /* RFC 9112 section 3: 501 for a method longer than any
             * implemented, before the header limit is reached. */
            if (cwist_http_method_overlong(conn->rbuf + lead, conn->len - lead)) {
                if (st) cwist_http_priv_nb_state_free(st);
                if (err_out) *err_out = CWIST_HTTP_PARSE_METHOD_NOT_IMPLEMENTED;
                return CWIST_RECV_FATAL;
            }
            if (conn->len >= CWIST_HTTP_READ_BUFFER_SIZE - 1) {
                cwist_metric_inc(cwist_metrics_registry(), CWIST_METRIC_HTTP_HEADER_OVERFLOW);
                CWIST_LOG_WARN(
                    "[http] dropping async connection: headers exceed %d-byte read buffer",
                    CWIST_HTTP_READ_BUFFER_SIZE);
                if (st) cwist_http_priv_nb_state_free(st);
                if (err_out)
                    *err_out = cwist_http_overflow_error(conn->rbuf, conn->len,
                                                         CWIST_HTTP_READ_BUFFER_SIZE - 1);
                return CWIST_RECV_FATAL;
            }
            /* Remember when this request's header budget started. */
            if (!st) {
                if (!now_sec) now_sec = cwist_fast_monotonic_sec();
                st = cwist_http_priv_nb_state_new(conn, now_sec);
            }
            if (!st) {
                if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                return CWIST_RECV_FATAL;
            }
            st->hdr_lead = lead;
            st->hdr_scanned = scanned;
            cwist_http_priv_nb_state_put(st);
            return CWIST_RECV_NEED_MORE;
        }

        /* #1515: a header block that arrived in one burst is held to the
         * same limit as one that trickled in. */
        header_len = (size_t)(header_end + 4 - conn->rbuf);
        if (header_len > CWIST_HTTP_READ_BUFFER_SIZE - 1) {
            cwist_metric_inc(cwist_metrics_registry(), CWIST_METRIC_HTTP_HEADER_OVERFLOW);
            CWIST_LOG_WARN("[http] dropping async connection: headers exceed %d-byte read buffer",
                           CWIST_HTTP_READ_BUFFER_SIZE);
            if (st) cwist_http_priv_nb_state_free(st);
            if (err_out)
                *err_out = cwist_http_overflow_error(conn->rbuf, header_len,
                                                     CWIST_HTTP_READ_BUFFER_SIZE - 1);
            return CWIST_RECV_FATAL;
        }
        req = cwist_http_parse_request_with_header_end(conn->rbuf, header_len, header_end, true,
                                                       err_out);
        if (!req) {
            if (st) cwist_http_priv_nb_state_free(st);
            return CWIST_RECV_FATAL;
        }
        if (st) {
            st->req = req;
            st->header_len = header_len;
        }

        if (req->content_length > CWIST_HTTP_MAX_BODY_SIZE) {
            if (st)
                cwist_http_priv_nb_state_free(st);
            else
                cwist_http_request_destroy(req);
            if (err_out) *err_out = CWIST_HTTP_PARSE_BODY_TOO_LARGE;
            return CWIST_RECV_FATAL;
        }

        /* RFC 9110 section 10.1.1: answer a validated Expect: 100-continue once, before
         * the stash accumulates the full body. Flags come from the header pass. */
        size_t body_received = conn->len - header_len;
        if (!conn->expect_continue_sent && cwist_http_expect_continue_due(req, body_received)) {
            static const char k_continue[] = "HTTP/1.1 100 Continue\r\n\r\n";
            const size_t k_continue_len = sizeof(k_continue) - 1;
            if (conn->reactor && !atomic_load(&cwist_http_priv_pool_stopping)) {
                /* Non-blocking C1M reactor path (#1927): never call blocking
                 * poll(POLLOUT, 30s) on the event loop. Stage 100 Continue after
                 * any coalesced obuf bytes and issue one speculative write; any
                 * unsent remainder stays in conn->obuf and is parked on POLLOUT
                 * by the turn-exit flush (cwist_http_coalesce_flush). */
                int flags = 0;
#if defined(MSG_NOSIGNAL)
                flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
                flags |= MSG_DONTWAIT;
#endif
                bool continue_deferred = false;
                if (cwist_http_coalesce_append(conn, k_continue, k_continue_len) != 0) {
                    /* obuf is at the 256 KiB cap: try draining first; if still
                     * full, allow a one-time +25-byte growth for the interim
                     * status line so turn-exit flush parks it in order. When a
                     * write returns CWIST_WRITE_PENDING, leave conn->obuf
                     * untouched (do not append, realloc, or reissue SSL_write)
                     * so OpenSSL's (buf, len) retry invariant stays intact
                     * (#2159). */
                    if (conn->olen > 0) {
                        struct iovec ob_iov = {.iov_base = conn->obuf, .iov_len = conn->olen};
                        size_t ob_sent = 0;
                        cwist_write_status_t obst =
                            cwist_http_priv_async_write_speculative(conn, &ob_iov, 1, flags, &ob_sent);
                        if (obst == CWIST_WRITE_DONE) {
                            conn->olen = 0;
                        } else if (obst == CWIST_WRITE_PENDING) {
                            if (ob_sent > 0) {
                                memmove(conn->obuf, conn->obuf + ob_sent, conn->olen - ob_sent);
                                conn->olen -= ob_sent;
                            }
                            continue_deferred = true;
                        } else if (obst == CWIST_WRITE_ERR) {
                            conn->olen = 0;
                            if (st)
                                cwist_http_priv_nb_state_free(st);
                            else
                                cwist_http_request_destroy(req);
                            if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                            return CWIST_RECV_FATAL;
                        }
                    }
                    if (!continue_deferred &&
                        cwist_http_coalesce_append(conn, k_continue, k_continue_len) != 0) {
                        size_t need = conn->olen + k_continue_len;
                        char *nb = cwist_alloc(need);
                        if (!nb) {
                            if (st)
                                cwist_http_priv_nb_state_free(st);
                            else
                                cwist_http_request_destroy(req);
                            if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                            return CWIST_RECV_FATAL;
                        }
                        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
                        if (conn->olen > 0) memcpy(nb, conn->obuf, conn->olen);
                        memcpy(nb + conn->olen, k_continue, k_continue_len);
                        cwist_free(conn->obuf);
                        conn->obuf = nb;
                        conn->ocap = need;
                        conn->olen = need;
                    }
                }
                if (!continue_deferred) {
                    struct iovec c_iov = {.iov_base = conn->obuf, .iov_len = conn->olen};
                    size_t c_sent = 0;
                    cwist_write_status_t cst =
                        cwist_http_priv_async_write_speculative(conn, &c_iov, 1, flags, &c_sent);
                    if (cst == CWIST_WRITE_DONE) {
                        conn->olen = 0;
                    } else if (cst == CWIST_WRITE_PENDING) {
                        if (c_sent > 0) {
                            memmove(conn->obuf, conn->obuf + c_sent, conn->olen - c_sent);
                            conn->olen -= c_sent;
                        }
                    } else {
                        conn->olen = 0;
                        if (st)
                            cwist_http_priv_nb_state_free(st);
                        else
                            cwist_http_request_destroy(req);
                        if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                        return CWIST_RECV_FATAL;
                    }
                    conn->expect_continue_sent = true;
                }
            } else {
                /* Classic/unit-test path (no reactor) or pool shutdown. */
                cwist_http_coalesce_flush_blocking(conn->fd, conn);
                if (conn->https_conn) {
                    cwist_http_priv_async_write_raw(conn, conn->fd, k_continue, k_continue_len);
                } else {
                    cwist_http_priv_send_100_continue(conn->fd);
                }
                conn->expect_continue_sent = true;
            }
        }
    }

    const bool te = req->te_chunked_seen;
    size_t body_received = conn->len - header_len;
    size_t consumed = header_len;

    if (req->content_length > 0) {
        if (body_received < (size_t)req->content_length) {
            /* Not all here yet; the request stays open under a progress
             * window (#1520) and the stash is sized for the full message. */
            if (!st) {
                if (!now_sec) now_sec = cwist_fast_monotonic_sec();
                st = cwist_http_priv_nb_state_new(conn, now_sec);
            }
            if (!st) {
                cwist_http_request_destroy(req);
                if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                return CWIST_RECV_FATAL;
            }
            st->req = req;
            st->header_len = header_len;
            if (!now_sec) now_sec = cwist_fast_monotonic_sec();
            if (!cwist_http_priv_nb_body_progress(st, body_received, now_sec))
                return cwist_http_priv_nb_receive_timeout(conn, st, err_out);
            if (!cwist_http_priv_async_stash_grow(conn, header_len + (size_t)req->content_length + 1)) {
                cwist_http_priv_nb_state_free(st);
                if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                return CWIST_RECV_FATAL;
            }
            cwist_http_priv_nb_state_put(st);
            return CWIST_RECV_NEED_MORE;
        }
        /* Zero-copy handover: a large body ending exactly at the stash end
         * moves buffer ownership to the request as a region view over the
         * payload, and the connection starts on a fresh stash. Both fill
         * paths keep rbuf[len] NUL-terminated, which is the adopted region's
         * terminating slot. Pipelined leftovers and small bodies keep the
         * copy path below. */
        if (!HTTP_CONN_PBUF_IS_BORROWED(conn) &&
            header_len + (size_t)req->content_length == conn->len &&
            (size_t)req->content_length >= CWIST_HTTP_BODY_ZC_MIN) {
            char *fresh = cwist_alloc(CWIST_HTTP_READ_BUFFER_SIZE);
            if (fresh) {
                if (cwist_full_gc_enabled()) cwist_gc_scope_disown(fresh);
                fresh[0] = '\0';
                conn->rbuf[conn->len] = '\0'; /* defensive: region NUL slot */
                cwist_sstring_adopt_region(req->body, conn->rbuf, header_len,
                                           (size_t)req->content_length);
                conn->rbuf = fresh;
                conn->cap = CWIST_HTTP_READ_BUFFER_SIZE;
                conn->len = 0;
                consumed = 0; /* nothing left to shift */
                /* Capacity was just provisioned for a large-body turn. */
                conn->stash_grown_sec = cwist_fast_monotonic_sec();
            }
        }
        if (consumed > 0) {
            char *body = cwist_alloc((size_t)req->content_length + 1);
            if (!body) {
                if (st)
                    cwist_http_priv_nb_state_free(st);
                else
                    cwist_http_request_destroy(req);
                if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                return CWIST_RECV_FATAL;
            }
            memcpy(body, conn->rbuf + header_len, (size_t)req->content_length);
            body[req->content_length] = '\0';
            cwist_sstring_adopt_len(req->body, body, (size_t)req->content_length);
            consumed += (size_t)req->content_length;
        }
    } else if (te) {
        /* Presence of TE implies parser-validated chunked framing.  Consume
         * incrementally into st->assembled and compact consumed chunk bytes
         * out of conn->rbuf so NEED_MORE turns are O(1) without altering
         * cwist_http_async_conn_t ABI layout. */
        if (!st) {
            if (!now_sec) now_sec = cwist_fast_monotonic_sec();
            st = cwist_http_priv_nb_state_new(conn, now_sec);
        }
        if (!st) {
            cwist_http_request_destroy(req);
            if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
            return CWIST_RECV_FATAL;
        }
        st->req = req;
        st->header_len = header_len;
        if (!st->assembled) {
            st->assembled = cwist_sstring_create();
            if (!st->assembled) {
                cwist_http_priv_nb_state_free(st);
                if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                return CWIST_RECV_FATAL;
            }
        }
        size_t pos = header_len;
        int scan = 0; /* 0 = need more, 1 = done, -1 = malformed, -2 = header overflow, -3 = body
                         too large */
        for (;;) {
            if (st->rem > 0) {
                size_t have = conn->len - pos;
                if (have == 0) {
                    scan = 0;
                    break;
                }
                size_t take = have < st->rem ? have : st->rem;
                if (st->assembled->size + take > CWIST_HTTP_MAX_BODY_SIZE) {
                    scan = -3;
                    break;
                }
                if (!http_chunk_append(st->assembled, conn->rbuf + pos, take)) {
                    scan = -1;
                    break;
                }
                pos += take;
                st->rem -= take;
                st->body_seen += take;
                if (st->rem == 0) st->need_crlf = true;
                continue;
            }
            if (st->need_crlf) {
                if (conn->len - pos < 2) {
                    scan = 0;
                    break;
                }
                if (conn->rbuf[pos] != '\r' || conn->rbuf[pos + 1] != '\n') {
                    scan = -1;
                    break;
                }
                pos += 2;
                st->need_crlf = false;
                continue;
            }
            if (st->in_trailers) {
                /* #1516: the trailer section is held to the request header
                 * limit.  Advance pos past each validated line so compaction
                 * drops it and later turns validate in O(n) total time. */
                size_t entry_pos = pos;
                size_t tpos = entry_pos;
                bool done = false;
                for (;;) {
                    if (conn->len - tpos < 2) break;
                    if (conn->rbuf[tpos] == '\r' && conn->rbuf[tpos + 1] == '\n') {
                        pos = tpos + 2;
                        done = true;
                        break;
                    }
                    char *tcrlf = memmem(conn->rbuf + tpos, conn->len - tpos, "\r\n", 2);
                    if (!tcrlf) break;
                    size_t trailer_len = (size_t)(tcrlf - (conn->rbuf + tpos));
                    if (!http_trailer_line_is_valid(conn->rbuf + tpos, trailer_len)) {
                        scan = -1;
                        break;
                    }
                    tpos = (size_t)(tcrlf - conn->rbuf) + 2;
                    size_t step = tpos - entry_pos;
                    if (step > CWIST_HTTP_READ_BUFFER_SIZE ||
                        st->trailer_bytes > CWIST_HTTP_READ_BUFFER_SIZE - step) {
                        scan = -2;
                        break;
                    }
                }
                if (scan < 0) break;
                if (done) {
                    size_t step = pos - entry_pos;
                    if (step > CWIST_HTTP_READ_BUFFER_SIZE ||
                        st->trailer_bytes > CWIST_HTTP_READ_BUFFER_SIZE - step) {
                        scan = -2;
                    } else {
                        st->trailer_bytes += step;
                        scan = 1;
                    }
                    break;
                }
                size_t step = tpos - entry_pos;
                if (step > CWIST_HTTP_READ_BUFFER_SIZE ||
                    st->trailer_bytes > CWIST_HTTP_READ_BUFFER_SIZE - step) {
                    scan = -2;
                    break;
                }
                st->trailer_bytes += step;
                pos = tpos;
                if (conn->len - pos > CWIST_HTTP_READ_BUFFER_SIZE - st->trailer_bytes) {
                    scan = -2;
                    break;
                }
                scan = 0;
                break;
            }
            /* #1516: a chunk-size line, extensions included, is bounded; the
             * scan resumes from the line start only (no rewind, no state). */
            char *crlf = memmem(conn->rbuf + pos, conn->len - pos, "\r\n", 2);
            if (!crlf) {
                if (conn->len - pos > HTTP_NB_CHUNK_LINE_MAX) {
                    scan = -1;
                    break;
                }
                scan = 0;
                break;
            }
            size_t line_len = (size_t)(crlf - (conn->rbuf + pos));
            if (line_len > HTTP_NB_CHUNK_LINE_MAX) {
                scan = -1;
                break;
            }
            size_t chunk_size = 0;
            int parse_rc = http_parse_chunk_size(conn->rbuf + pos, line_len, &chunk_size);
            if (parse_rc != 0) {
                scan = parse_rc == -2 ? -3 : -1;
                break;
            }
            pos += line_len + 2;
            if (chunk_size == 0) {
                st->in_trailers = true;
                continue;
            }
            if (chunk_size > CWIST_HTTP_MAX_BODY_SIZE ||
                st->assembled->size + chunk_size > CWIST_HTTP_MAX_BODY_SIZE) {
                scan = -3;
                break;
            }
            st->rem = chunk_size;
        }
        /* Compact the framing consumed out of this message so NEED_MORE
         * turns stay O(1); on the trailer path pos marks the section start,
         * which slides the validated trailers to the stash head. */
        if (pos > header_len) {
            size_t rem_bytes = conn->len - pos;
            if (rem_bytes > 0) memmove(conn->rbuf + header_len, conn->rbuf + pos, rem_bytes);
            conn->len = header_len + rem_bytes;
            conn->rbuf[conn->len] = '\0';
        }
        if (scan <= 0) {
            if (scan == 0) {
                if (!now_sec) now_sec = cwist_fast_monotonic_sec();
                if (!cwist_http_priv_nb_body_progress(st, st->body_seen, now_sec))
                    return cwist_http_priv_nb_receive_timeout(conn, st, err_out);
                if (!cwist_http_priv_async_stash_grow(conn, conn->len + 4096)) {
                    cwist_http_priv_nb_state_free(st);
                    if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                    return CWIST_RECV_FATAL;
                }
                cwist_http_priv_nb_state_put(st);
                return CWIST_RECV_NEED_MORE;
            }
            cwist_http_priv_nb_state_free(st);
            if (err_out) {
                if (scan == -2)
                    *err_out = CWIST_HTTP_PARSE_HEADER_OVERFLOW;
                else if (scan == -3)
                    *err_out = CWIST_HTTP_PARSE_BODY_TOO_LARGE;
                else
                    *err_out = CWIST_HTTP_PARSE_MALFORMED;
            }
            return CWIST_RECV_FATAL;
        }
        /* Complete: hand the assembled body over to the request. */
        cwist_sstring *assembled = st->assembled;
        st->assembled = NULL;
        st->req = NULL;
        cwist_http_priv_nb_state_free(st);
        st = NULL;
        char *data = assembled->data;
        size_t dlen = assembled->size;
        assembled->data = NULL;
        assembled->size = 0;
        cwist_sstring_destroy(assembled);
        cwist_sstring_adopt_len(req->body, data, dlen);
    }

    /* Shift the leftover (pipelined bytes) to the stash head. */
    size_t leftover = conn->len - consumed;
    if (leftover > 0) memmove(conn->rbuf, conn->rbuf + consumed, leftover);
    conn->len = leftover;
    conn->rbuf[leftover] = '\0';
    conn->expect_continue_sent = false;

    if (st) {
        st->req = NULL; /* ownership of req moves to the caller */
        cwist_http_priv_nb_state_free(st);
    }
    req->client_fd = conn->fd;
    *out = req;
    return CWIST_RECV_OK;
}

/* --- End Non-blocking Request Assembly --- */
#endif /* !CWIST_PLATFORM_NO_SOCKETS (socket receive) */
