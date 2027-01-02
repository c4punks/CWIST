/**
 * @file multipart.c
 * @brief RFC 7578 multipart/form-data parser - wrapper around multipart-parser-c.
 */

#include <cwist/net/http/multipart.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <ctype.h>
#include "multipart_parser.h"

typedef struct {
    char header_field[256];
    size_t header_field_len;
    char header_value[4096];
    size_t header_value_len;
    /* Set once a value was delivered for the current header, even an empty
     * one; header_value_len alone cannot express "seen but empty". */
    bool have_value;
    bool have_disposition;
    bool have_content_type;

    char *name;
    char *filename;
    char content_type[256];

    /* The whole body is parsed in one multipart_parser_execute() call, so a
     * part's data is always one contiguous range of it: the fragments the
     * parser reports (including the CR/LF/boundary-prefix bytes it held back
     * and replays) are consecutive bytes of the body. Record the range and
     * copy it once when the part ends, instead of growing a buffer per
     * fragment. */
    const char *body;     ///< Body being parsed.
    size_t body_len;      ///< Length of @p body.
    const char *data_start; ///< Start of the current part's data in @p body, or NULL.
    size_t data_len;      ///< Bytes of the current part's data seen so far.

    bool body_end;
    size_t part_count;
    size_t max_parts;
    cwist_multipart_field **next_field;
    cwist_multipart_result *result;
} mp_parse_ctx;

static int mp_parse_headers(mp_parse_ctx *ctx);

/** Buffer one header-name fragment, rejecting over-limit metadata and NUL bytes. */
static int mp_on_header_field(multipart_parser *p, const char *at, size_t len) {
    mp_parse_ctx *ctx = (mp_parse_ctx *)multipart_parser_get_data(p);
    if (ctx->have_value && mp_parse_headers(ctx) != 0) return 1;
    if (len > 0 && (!at || memchr(at, '\0', len) != NULL)) return 1;
    if (len >= sizeof(ctx->header_field) - ctx->header_field_len) return 1;
    if (len > 0) memcpy(ctx->header_field + ctx->header_field_len, at, len);
    ctx->header_field_len += len;
    return 0;
}

/** Buffer one header-value fragment, rejecting over-limit metadata and NUL bytes. */
static int mp_on_header_value(multipart_parser *p, const char *at, size_t len) {
    mp_parse_ctx *ctx = (mp_parse_ctx *)multipart_parser_get_data(p);
    ctx->have_value = true;
    if (len > 0 && (!at || memchr(at, '\0', len) != NULL)) return 1;
    if (len >= sizeof(ctx->header_value) - ctx->header_value_len) return 1;
    if (len > 0) memcpy(ctx->header_value + ctx->header_value_len, at, len);
    ctx->header_value_len += len;
    return 0;
}

/* RFC 9110 tchar LUT. */
static const unsigned char mp_tchar_lut[256] = {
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

/* RFC 2046 bcharsnospace + SP LUT. */
static const unsigned char mp_boundary_lut[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    1, 0, 0, 0, 0, 0, 0, 1, 1, 1, 0, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 1, 0, 1,
    0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 1,
    0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
};

static bool mp_token_char(unsigned char c) {
    return mp_tchar_lut[c] != 0;
}

static bool mp_boundary_is_valid(const char *boundary, size_t len) {
    if (!boundary || len == 0 || len > 70 || boundary[len - 1] == ' ') return false;
    for (size_t i = 0; i < len; i++) {
        if (!mp_boundary_lut[(unsigned char)boundary[i]]) return false;
    }
    return true;
}

/** Advance to the ';' that ends the current parameter, stepping over
 * quoted-strings (RFC 9110 section 5.6.4) so a ';' or "name=" inside quotes
 * is never taken as the start of another parameter. */
static const char *mp_skip_param(const char *p) {
    while (*p && *p != ';') {
        if (*p == '"') {
            p++;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1]) p++;
                p++;
            }
            if (!*p) break;
        }
        p++;
    }
    return p;
}

static int mp_disposition_param(const char *value, const char *key, char **out) {
    size_t key_len = strlen(key);
    const char *p = value;
    char *found = NULL;
    while (*p) {
        while (isspace((unsigned char)*p) || *p == ';') p++;
        if (!*p) break;
        if (strncasecmp(p, key, key_len) != 0) {
            p = mp_skip_param(p);
            continue;
        }
        const char *name_end = p + key_len;
        if (*name_end != '=' && !isspace((unsigned char)*name_end)) {
            p = mp_skip_param(p);
            continue;
        }
        p = name_end;
        while (isspace((unsigned char)*p)) p++;
        if (*p != '=') {
            p = mp_skip_param(p);
            continue;
        }
        if (found) {
            cwist_free(found);
            return -1;
        }
        p++;
        while (isspace((unsigned char)*p)) p++;

        size_t cap = strlen(value) + 1;
        char *decoded = (char *)cwist_alloc(cap);
        if (!decoded) return -1;
        size_t out_len = 0;
        if (*p == '"') {
            p++;
            bool closed = false;
            while (*p) {
                if (*p == '"') {
                    closed = true;
                    break;
                }
                if (*p == '\\') {
                    p++;
                    if (!*p) goto invalid;
                }
                if (out_len + 1 >= cap) goto invalid;
                decoded[out_len++] = *p++;
            }
            if (!closed) goto invalid;
            p++;
        } else {
            while (*p && *p != ';' && !isspace((unsigned char)*p)) {
                if (!mp_token_char((unsigned char)*p) || out_len + 1 >= cap) goto invalid;
                decoded[out_len++] = *p++;
            }
        }
        while (isspace((unsigned char)*p)) p++;
        if (*p && *p != ';') goto invalid;
        decoded[out_len] = '\0';
        found = decoded;
        if (*p == ';') p++;
        continue;

    invalid:
        cwist_free(decoded);
        cwist_free(found);
        return -1;
    }
    if (found) {
        cwist_free(*out);
        *out = found;
        return 1;
    }
    return 0;
}

static int mp_hex_nibble(unsigned char c) {
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
    return -1;
}

/**
 * @brief Decode an RFC 5987 / RFC 8187 ext-value ("charset'lang'percent-encoded").
 *
 * Strips the charset and optional language tag prefix and percent-decodes the
 * value bytes. Rejects malformed syntax, unsupported charsets, truncated/bad
 * percent escapes, and percent-encoded NUL bytes (%00).
 */
static char *mp_decode_rfc5987(const char *ext) {
    if (!ext) return NULL;
    const char *q1 = strchr(ext, '\'');
    if (!q1 || q1 == ext) return NULL;
    const char *q2 = strchr(q1 + 1, '\'');
    if (!q2) return NULL;

    size_t clen = (size_t)(q1 - ext);
    bool is_latin1 = false;
    if ((clen == 5 && strncasecmp(ext, "utf-8", 5) == 0) ||
        (clen == 4 && strncasecmp(ext, "utf8", 4) == 0) ||
        (clen == 8 && strncasecmp(ext, "us-ascii", 8) == 0) ||
        (clen == 5 && strncasecmp(ext, "ascii", 5) == 0)) {
        is_latin1 = false;
    } else if (clen == 10 && strncasecmp(ext, "iso-8859-1", 10) == 0) {
        is_latin1 = true;
    } else {
        return NULL;
    }

    const char *p = q2 + 1;
    size_t slen = strlen(p);
    if (slen > (SIZE_MAX - 1) / 2) return NULL;
    size_t cap = (is_latin1 ? slen * 2 : slen) + 1;
    char *out = (char *)cwist_alloc(cap);
    if (!out) return NULL;

    size_t out_len = 0;
    while (*p) {
        unsigned char byte;
        if (*p == '%') {
            int hi = mp_hex_nibble((unsigned char)p[1]);
            int lo = hi < 0 ? -1 : mp_hex_nibble((unsigned char)p[2]);
            if (lo < 0) {
                cwist_free(out);
                return NULL;
            }
            byte = (unsigned char)((hi << 4) | lo);
            if (byte == 0) {
                cwist_free(out);
                return NULL;
            }
            p += 3;
        } else {
            byte = (unsigned char)*p++;
        }

        if (is_latin1 && byte >= 0x80) {
            out[out_len++] = (char)(0xC0u | (byte >> 6));
            out[out_len++] = (char)(0x80u | (byte & 0x3Fu));
        } else {
            out[out_len++] = (char)byte;
        }
    }
    out[out_len] = '\0';
    return out;
}

/* Strip ASCII control bytes and path-traversal components from a parsed
 * filename in place. Preserves valid UTF-8 bytes and bare internal backslashes
 * (RFC 9110 quoted-string escapes such as "a\\b.txt"). */
static void mp_sanitize_filename(char *filename) {
    if (!filename) return;
    size_t r = 0, w = 0;
    while (filename[r] != '\0') {
        unsigned char c = (unsigned char)filename[r++];
        if (c < 0x20 || c == 0x7F) continue;
        filename[w++] = (char)c;
    }
    filename[w] = '\0';

    char *base = filename;
    char *slash = strrchr(base, '/');
    if (slash) base = slash + 1;

    bool win_path = (base[0] == '\\') ||
                    (isalpha((unsigned char)base[0]) && base[1] == ':' &&
                     (base[2] == '\\' || base[2] == '\0')) ||
                    (strstr(base, "..\\") != NULL) ||
                    (strstr(base, "\\..") != NULL);
    if (win_path) {
        char *bslash = strrchr(base, '\\');
        if (bslash) {
            base = bslash + 1;
        } else if (isalpha((unsigned char)base[0]) && base[1] == ':') {
            base += 2;
        }
    }

    if (strcmp(base, ".") == 0 || strcmp(base, "..") == 0) {
        filename[0] = '\0';
        return;
    }
    if (base != filename) {
        memmove(filename, base, strlen(base) + 1);
    }
}

/** Finalize one complete header pair without accepting truncated values. */
static int mp_parse_headers(mp_parse_ctx *ctx) {
    ctx->header_field[ctx->header_field_len] = '\0';
    ctx->header_value[ctx->header_value_len] = '\0';

    if (strcasecmp(ctx->header_field, "Content-Disposition") == 0) {
        if (ctx->have_disposition) return 1;
        const char *disposition = ctx->header_value;
        while (*disposition == ' ' || *disposition == '\t') disposition++;
        const char *end = disposition + strlen(disposition);
        const char *semicolon = memchr(disposition, ';', (size_t)(end - disposition));
        const char *type_end = semicolon ? semicolon : end;
        while (type_end > disposition && (type_end[-1] == ' ' || type_end[-1] == '\t')) type_end--;
        if ((size_t)(type_end - disposition) != 9 ||
            strncasecmp(disposition, "form-data", 9) != 0)
            return 1;
        char *ext_filename = NULL;
        int ext_rc = mp_disposition_param(ctx->header_value, "filename*", &ext_filename);
        if (mp_disposition_param(ctx->header_value, "name", &ctx->name) < 0 ||
            mp_disposition_param(ctx->header_value, "filename", &ctx->filename) < 0 ||
            ext_rc < 0) {
            cwist_free(ext_filename);
            return 1;
        }
        if (ext_rc > 0) {
            char *decoded_ext = mp_decode_rfc5987(ext_filename);
            cwist_free(ext_filename);
            if (!decoded_ext) return 1;
            cwist_free(ctx->filename);
            ctx->filename = decoded_ext;
        }
        if (ctx->filename) mp_sanitize_filename(ctx->filename);
        ctx->have_disposition = true;
    } else if (strcasecmp(ctx->header_field, "Content-Type") == 0) {
        if (ctx->have_content_type) return 1;
        size_t vlen = strlen(ctx->header_value);
        if (vlen >= sizeof(ctx->content_type)) return 1;
        strcpy(ctx->content_type, ctx->header_value);
        ctx->have_content_type = true;
    }

    ctx->header_field_len = 0;
    ctx->header_value_len = 0;
    ctx->have_value = false;
    return 0;
}

static int mp_on_headers_complete(multipart_parser *p) {
    mp_parse_ctx *ctx = (mp_parse_ctx *)multipart_parser_get_data(p);
    return mp_parse_headers(ctx);
}

/**
 * @brief multipart-parser-c callback: start of a new part.
 *
 * Flushes any pending header pair and resets header/name/filename/content_type
 * buffers and the recorded data range.
 *
 * @param p Parser instance (carries mp_parse_ctx).
 * @return 0 on success.
 */
static int mp_on_part_data_begin(multipart_parser *p) {
    mp_parse_ctx *ctx = (mp_parse_ctx *)multipart_parser_get_data(p);
    if (ctx->max_parts > 0 && ctx->part_count >= ctx->max_parts) return 1;
    ctx->part_count++;
    if (ctx->have_value && mp_parse_headers(ctx) != 0) return 1;
    ctx->header_field_len = 0;
    ctx->header_value_len = 0;
    ctx->have_value = false;
    ctx->have_disposition = false;
    ctx->have_content_type = false;
    cwist_free(ctx->name);
    cwist_free(ctx->filename);
    ctx->name = NULL;
    ctx->filename = NULL;
    ctx->content_type[0] = '\0';
    ctx->data_start = NULL;
    ctx->data_len = 0;
    return 0;
}

/**
 * @brief multipart-parser-c callback: part body fragment received.
 *
 * Extends the current part's data range by @p len bytes. The first fragment
 * of a part (possibly empty) points into the body and fixes where the range
 * starts; later fragments may point at the parser's lookbehind copy of body
 * bytes, so only their length is used.
 *
 * @param p Parser instance (carries mp_parse_ctx).
 * @param at Pointer to the fragment.
 * @param len Fragment length.
 * @return 0 on success, 1 if the range would leave the body (aborts parsing).
 */
static int mp_on_part_data(multipart_parser *p, const char *at, size_t len) {
    mp_parse_ctx *ctx = (mp_parse_ctx *)multipart_parser_get_data(p);
    uintptr_t body = (uintptr_t)ctx->body;
    if (!ctx->data_start) {
        uintptr_t start = (uintptr_t)at;
        if (!ctx->body || start < body || start - body > ctx->body_len) return 1;
        ctx->data_start = at;
    }
    if (len > SIZE_MAX - ctx->data_len) return 1;
    size_t needed = ctx->data_len + len;
    size_t avail = ctx->body_len - (size_t)((uintptr_t)ctx->data_start - body);
    if (needed > avail) return 1;
    ctx->data_len = needed;
    return 0;
}

/**
 * @brief multipart-parser-c callback: end of a part.
 *
 * Allocates a cwist_multipart_field, transfers name/filename ownership,
 * copies the part's data range out of the body in one allocation, and
 * copies content_type. The field is prepended to ctx->result->fields and
 * the accumulation state is reset to empty.
 *
 * @param p Parser instance (carries mp_parse_ctx).
 * @return 0 on success, 1 if memory allocation failed (aborts parsing).
 */
static int mp_on_part_data_end(multipart_parser *p) {
    mp_parse_ctx *ctx = (mp_parse_ctx *)multipart_parser_get_data(p);
    if (!ctx->have_disposition || !ctx->name) return 1;
    char *data = NULL;
    if (ctx->data_len > 0) {
        /* One extra byte keeps data NUL-terminated, as the old growing
         * buffer did; callers read text parts as C strings. */
        if (ctx->data_len == SIZE_MAX) return 1;
        data = (char *)cwist_alloc(ctx->data_len + 1);
        if (!data) return 1;
        memcpy(data, ctx->data_start, ctx->data_len);
        data[ctx->data_len] = '\0';
    }
    cwist_multipart_field *field =
        (cwist_multipart_field *)cwist_alloc(sizeof(cwist_multipart_field));
    if (!field) {
        cwist_free(data);
        return 1;
    }
    memset(field, 0, sizeof(*field));

    field->name = ctx->name;
    field->filename = ctx->filename;
    ctx->name = NULL;
    ctx->filename = NULL;
    if (ctx->content_type[0]) {
        field->content_type = (char *)cwist_alloc(strlen(ctx->content_type) + 1);
        if (!field->content_type) {
            cwist_free(field->name);
            cwist_free(field->filename);
            cwist_free(field);
            cwist_free(data);
            return 1;
        }
        strcpy(field->content_type, ctx->content_type);
    }
    field->data = data;
    field->data_len = ctx->data_len;
    *ctx->next_field = field;
    ctx->next_field = &field->next;

    ctx->data_start = NULL;
    ctx->data_len = 0;
    return 0;
}

static int mp_on_body_end(multipart_parser *p) {
    mp_parse_ctx *ctx = (mp_parse_ctx *)multipart_parser_get_data(p);
    ctx->body_end = true;
    return 0;
}

/* Build the KMP longest-proper-prefix-suffix table for @p needle. */
static void mp_build_lps(const char *needle, size_t needle_len, size_t *lps) {
    lps[0] = 0;
    size_t len = 0;
    for (size_t i = 1; i < needle_len;) {
        if (needle[i] == needle[len]) {
            lps[i++] = ++len;
        } else if (len > 0) {
            len = lps[len - 1];
        } else {
            lps[i++] = 0;
        }
    }
}

/* Find @p needle in @p hay in O(hay_len) time using KMP; NULL when absent. */
static const char *mp_find(const char *hay, size_t hay_len, const char *needle, size_t needle_len,
                           const size_t *lps) {
    if (needle_len == 0 || hay_len < needle_len) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < hay_len;) {
        if (j == 0) {
            if (hay_len - i < needle_len) return NULL;
            const char *hit =
                (const char *)memchr(hay + i, needle[0], hay_len - i - needle_len + 1);
            if (!hit) return NULL;
            i = (size_t)(hit - hay);
        }
        if (hay[i] == needle[j]) {
            i++;
            j++;
            if (j == needle_len) return hay + (i - needle_len);
        } else if (j > 0) {
            j = lps[j - 1];
        } else {
            i++;
        }
    }
    return NULL;
}

/* Length of the transport padding (spaces and tabs, RFC 2046 section 5.1.1)
 * after a dash-boundary at @p p, or -1 when no CRLF or "--" follows it, so
 * the bytes are not a delimiter line. */
static long mp_padding_len(const char *p, const char *end) {
    if (end - p >= 2 && p[0] == '-' && p[1] == '-') return 0;
    const char *q = p;
    while (q < end && (*q == ' ' || *q == '\t')) q++;
    if (end - q >= 2 && q[0] == '\r' && q[1] == '\n') return (long)(q - p);
    return -1;
}

/* RFC 2046 section 5.1.1 (#1669): text before the first delimiter (the
 * preamble) is ignored, and a delimiter line may end in whitespace.
 * multipart-parser-c accepts neither, so the body is trimmed to its first
 * delimiter and, only when some delimiter carries padding, copied without
 * it. Returns the body to parse; *owned is set when it is a copy. */
static const char *mp_normalize(const char *body, size_t body_len, const char *dash_boundary,
                                size_t dlen, size_t *out_len, char **owned) {
    *owned = NULL;
    if (dlen > SIZE_MAX - 2) return NULL;
    size_t clen = dlen + 2;
    char stack_crlf[128];
    size_t stack_lps[128];
    char *crlf_boundary = stack_crlf;
    size_t *lps = stack_lps;
    char *heap_crlf = NULL;
    size_t *heap_lps = NULL;
    if (clen > sizeof(stack_crlf)) {
        heap_crlf = (char *)cwist_alloc(clen);
        if (!heap_crlf) return NULL;
        crlf_boundary = heap_crlf;
    }
    if (clen > sizeof(stack_lps) / sizeof(stack_lps[0])) {
        if (clen > SIZE_MAX / sizeof(size_t)) {
            cwist_free(heap_crlf);
            return NULL;
        }
        heap_lps = (size_t *)cwist_alloc(clen * sizeof(size_t));
        if (!heap_lps) {
            cwist_free(heap_crlf);
            return NULL;
        }
        lps = heap_lps;
    }
    crlf_boundary[0] = '\r';
    crlf_boundary[1] = '\n';
    memcpy(crlf_boundary + 2, dash_boundary, dlen);
    mp_build_lps(crlf_boundary, clen, lps);
    bool has_crlf = memchr(dash_boundary, '\r', dlen) != NULL ||
                    memchr(dash_boundary, '\n', dlen) != NULL;

    const char *result = NULL;
    const char *end = body + body_len;
    const char *first = NULL;
    if (body_len >= dlen && memcmp(body, dash_boundary, dlen) == 0 &&
        mp_padding_len(body + dlen, end) >= 0) {
        first = body;
    } else {
        const char *p = body;
        while ((p = mp_find(p, (size_t)(end - p), crlf_boundary, clen, lps)) != NULL) {
            if (mp_padding_len(p + clen, end) >= 0) {
                first = p + 2;
                break;
            }
            p += has_crlf ? 1 : clen;
        }
    }
    if (!first) {
        *out_len = body_len;
        result = body; /* not a valid body; the parser reports it */
        goto cleanup;
    }

    /* Find padded delimiters: the first one, then each "\r\n" + boundary. */
    bool padded = mp_padding_len(first + dlen, end) > 0;
    for (const char *p = first + dlen; !padded;) {
        p = mp_find(p, (size_t)(end - p), crlf_boundary, clen, lps);
        if (!p) break;
        if (mp_padding_len(p + clen, end) > 0) padded = true;
        p += has_crlf ? 1 : clen;
    }
    if (!padded) {
        *out_len = (size_t)(end - first);
        result = first;
        goto cleanup;
    }

    char *copy = (char *)cwist_alloc((size_t)(end - first) + 1);
    if (!copy) goto cleanup;
    size_t used = 0;
    const char *src = first;
    memcpy(copy, src, dlen);
    used += dlen;
    src += dlen;
    long first_pad = mp_padding_len(src, end);
    if (first_pad > 0) src += first_pad;
    while (src < end) {
        const char *d = mp_find(src, (size_t)(end - src), crlf_boundary, clen, lps);
        if (!d) {
            size_t tail = (size_t)(end - src);
            memcpy(copy + used, src, tail);
            used += tail;
            break;
        }
        size_t chunk = (size_t)(d - src) + clen;
        memcpy(copy + used, src, chunk);
        used += chunk;
        src += chunk;
        long pad = mp_padding_len(src, end);
        if (pad > 0) src += pad;
    }
    copy[used] = '\0';
    *owned = copy;
    *out_len = used;
    result = copy;

cleanup:
    cwist_free(heap_crlf);
    cwist_free(heap_lps);
    return result;
}

/**
 * @brief Parse a multipart/form-data body into a field list.
 *
 * Runs the multipart-parser-c state machine over @p body with @p boundary
 * (the boundary without leading dashes). On malformed or truncated input the
 * parser stops early and NULL is returned, with all intermediate state freed.
 *
 * @param body Raw body bytes; must not be NULL.
 * @param body_len Length of @p body in bytes.
 * @param boundary MIME boundary string, without the leading "--".
 * @return Newly allocated cwist_multipart_result on success (caller owns it,
 *         release with cwist_multipart_result_destroy), NULL on invalid
 *         arguments, malformed input, or allocation failure.
 */
cwist_multipart_result *cwist_multipart_parse(const char *body, size_t body_len,
                                              const char *boundary) {
    if (!body || body_len == 0 || !boundary) return NULL;

    /* Reject empty or over-limit boundaries (RFC 2046 section 5.1.1 caps
     * boundary length at 70 bytes) before calling multipart_parser_init(),
     * which computes its allocation from strlen(boundary) without overflow
     * checks. The bounded scan avoids reading past 71 bytes on input. */
    size_t blen = 0;
    while (blen <= 70 && boundary[blen] != '\0') blen++;
    if (!mp_boundary_is_valid(boundary, blen)) return NULL;

    cwist_multipart_result *result =
        (cwist_multipart_result *)cwist_alloc(sizeof(cwist_multipart_result));
    if (!result) return NULL;
    result->fields = NULL;

    mp_parse_ctx ctx = {0};
    ctx.result = result;
    ctx.next_field = &result->fields;
    ctx.body = body;
    ctx.body_len = body_len;
    ctx.max_parts = CWIST_MULTIPART_STREAM_DEFAULT_MAX_PARTS;

    multipart_parser_settings settings = {
        .on_header_field = mp_on_header_field,
        .on_header_value = mp_on_header_value,
        .on_headers_complete = mp_on_headers_complete,
        .on_part_data_begin = mp_on_part_data_begin,
        .on_part_data = mp_on_part_data,
        .on_part_data_end = mp_on_part_data_end,
        .on_body_end = mp_on_body_end,
    };

    /* multipart-parser-c expects the leading dashes in the boundary. */
    cwist_scratch_t parser_boundary_s CWIST_SCRATCH_DEFER = {0};
    char *parser_boundary = (char *)cwist_scratch_alloc(&parser_boundary_s, blen + 3);
    if (!parser_boundary) {
        cwist_free(result);
        return NULL;
    }
    memcpy(parser_boundary, "--", 2);
    memcpy(parser_boundary + 2, boundary, blen);
    parser_boundary[blen + 2] = '\0';

    multipart_parser *parser = multipart_parser_init(parser_boundary, &settings);
    if (!parser) {
        cwist_free(result);
        return NULL;
    }
    multipart_parser_set_data(parser, &ctx);
    char *normalized = NULL;
    size_t parse_len = 0;
    const char *parse_body =
        mp_normalize(body, body_len, parser_boundary, blen + 2, &parse_len, &normalized);
    if (!parse_body) {
        multipart_parser_free(parser);
        cwist_free(result);
        return NULL;
    }
    ctx.body = parse_body;
    ctx.body_len = parse_len;
    size_t consumed = multipart_parser_execute(parser, parse_body, parse_len);
    multipart_parser_free(parser);

    cwist_free(ctx.name);
    cwist_free(ctx.filename);

    /* The parser can consume a truncated body without seeing its close delimiter. */
    cwist_free(normalized);
    if (consumed != parse_len || !ctx.body_end) {
        cwist_multipart_result_destroy(result);
        return NULL;
    }

    return result;
}

/**
 * @brief Destroy a parse result and everything it owns.
 *
 * Frees every field's name, filename, content_type, and data, then the field
 * nodes and the result itself. Safe to call with NULL.
 *
 * @param result Result returned by cwist_multipart_parse, or NULL.
 */
void cwist_multipart_result_destroy(cwist_multipart_result *result) {
    if (!result) return;
    cwist_multipart_field *curr = result->fields;
    while (curr) {
        cwist_multipart_field *next = curr->next;
        cwist_free(curr->name);
        cwist_free(curr->filename);
        cwist_free(curr->content_type);
        cwist_free(curr->data);
        cwist_free(curr);
        curr = next;
    }
    cwist_free(result);
}

/**
 * @brief Extract the boundary parameter from a Content-Type header value.
 *
 * Scans semicolon-separated parameters of @p content_type, skipping optional
 * whitespace, and accepts both quoted and unquoted boundary values.
 *
 * @param content_type Content-Type header value, e.g. from the request; may be
 *                     NULL.
 * @return Newly allocated NUL-terminated boundary string (caller frees with
 *         cwist_free), or NULL if no boundary parameter is present or
 *         allocation failed.
 */
char *cwist_multipart_extract_boundary(const char *content_type) {
    if (!content_type) return NULL;
    const char *p = content_type;
    char *found = NULL;
    while (*p) {
        while (*p && (isspace((unsigned char)*p) || *p == ';')) p++;
        if (strncasecmp(p, "boundary", 8) == 0) {
            p += 8;
            while (*p && isspace((unsigned char)*p)) p++;
            if (*p == '=') {
                if (found) {
                    cwist_free(found);
                    return NULL;
                }
                p++;
                while (*p && isspace((unsigned char)*p)) p++;
                const char *start = p;
                const char *value_end = NULL;
                bool quoted = *p == '"';
                if (quoted) {
                    start = ++p;
                    while (*p && *p != '"') {
                        if (*p == '\\') {
                            p++;
                            if (!*p) return NULL;
                        }
                        p++;
                    }
                    if (*p != '"') return NULL;
                    value_end = p++;
                } else {
                    while (*p && *p != ';' && !isspace((unsigned char)*p)) p++;
                    value_end = p;
                }
                size_t len = (size_t)(value_end - start);
                if (len == 0) return NULL;
                while (isspace((unsigned char)*p)) p++;
                if (*p && *p != ';') return NULL;
                char *boundary = (char *)cwist_alloc(len + 1);
                if (!boundary) return NULL;
                size_t out = 0;
                for (size_t i = 0; i < len; i++) {
                    if (quoted && start[i] == '\\') i++;
                    boundary[out++] = start[i];
                }
                boundary[out] = '\0';
                if (!mp_boundary_is_valid(boundary, out)) {
                    cwist_free(boundary);
                    return NULL;
                }
                found = boundary;
                if (*p == ';') p++;
                continue;
            }
        }
        p = mp_skip_param(p);
        if (*p == ';') p++;
    }
    return found;
}

/* =========================================================================
 * Incremental / Streaming Multipart Parser (cwist_multipart_stream_t)
 * ========================================================================= */

typedef enum {
    MP_S_PREAMBLE = 0,
    MP_S_PREAMBLE_AFTER_BOUNDARY,
    MP_S_HEADER,
    MP_S_PART_DATA,
    MP_S_DATA_AFTER_BOUNDARY,
    MP_S_EPILOGUE
} mp_stream_state_t;

typedef enum {
    MP_AFTER_START = 0,
    MP_AFTER_DASH,
    MP_AFTER_PAD,
    MP_AFTER_CR
} mp_after_substate_t;

struct cwist_multipart_stream {
    cwist_multipart_stream_callbacks_t cbs;
    void *user_ctx;

    /* "\r\n--" + boundary (max 2 + 2 + 70 = 74 bytes). */
    char crlf_boundary[76];
    size_t lps[76];
    size_t clen;

    mp_stream_state_t state;
    mp_after_substate_t after_sub;
    size_t match_pos;

    /* Transport padding / dash / CR lookahead after matching "\r\n--boundary". */
    char after_buf[256];
    size_t after_len;

    /* Configurable security limits. */
    size_t max_part_headers_bytes;
    size_t max_parts;
    size_t part_count;

    /* Current part header parsing state. */
    size_t header_bytes_seen;
    bool header_expect_lf;
    char *line_buf;
    size_t line_len;
    size_t line_cap;

    bool have_disposition;
    bool have_content_type;
    char *cur_name;
    char *cur_filename;
    char cur_content_type[256];

    bool failed;
};

static void mp_stream_reset_part_meta(cwist_multipart_stream_t *s) {
    cwist_free(s->cur_name);
    cwist_free(s->cur_filename);
    s->cur_name = NULL;
    s->cur_filename = NULL;
    s->cur_content_type[0] = '\0';
    s->have_disposition = false;
    s->have_content_type = false;
}

static int mp_stream_begin_headers(cwist_multipart_stream_t *s) {
    if (s->part_count >= s->max_parts) {
        s->failed = true;
        return -1;
    }
    s->part_count++;
    mp_stream_reset_part_meta(s);
    s->header_bytes_seen = 0;
    s->header_expect_lf = false;
    s->line_len = 0;
    s->state = MP_S_HEADER;
    return 0;
}

static int mp_stream_emit_data(cwist_multipart_stream_t *s, const char *data, size_t len) {
    if (len == 0 || !s->cbs.on_part_data) return 0;
    if (s->cbs.on_part_data(data, len, s->user_ctx) != 0) {
        s->failed = true;
        return -1;
    }
    return 0;
}

static int mp_stream_end_part(cwist_multipart_stream_t *s) {
    int rc = 0;
    if (s->cbs.on_part_end) {
        rc = s->cbs.on_part_end(s->user_ctx);
    }
    mp_stream_reset_part_meta(s);
    if (rc != 0) {
        s->failed = true;
        return -1;
    }
    return 0;
}

static int mp_stream_append_line_byte(cwist_multipart_stream_t *s, char c) {
    if (s->line_len + 1 >= s->line_cap) {
        size_t max_cap =
            (s->max_part_headers_bytes < SIZE_MAX) ? (s->max_part_headers_bytes + 1) : SIZE_MAX;
        size_t new_cap;
        if (s->line_cap > SIZE_MAX / 2) {
            new_cap = max_cap;
        } else {
            new_cap = s->line_cap ? s->line_cap * 2 : 256;
            if (new_cap > max_cap) new_cap = max_cap;
        }
        if (new_cap <= s->line_len + 1) {
            s->failed = true;
            return -1;
        }
        char *nb = (char *)cwist_realloc(s->line_buf, new_cap);
        if (!nb) {
            s->failed = true;
            return -1;
        }
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
        s->line_buf = nb;
        s->line_cap = new_cap;
    }
    s->line_buf[s->line_len++] = c;
    return 0;
}

static int mp_stream_parse_header_line(cwist_multipart_stream_t *s, const char *line, size_t len) {
    const char *colon = (const char *)memchr(line, ':', len);
    if (!colon || colon == line) return -1;

    size_t field_len = (size_t)(colon - line);
    if (field_len >= 256) return -1;
    for (size_t i = 0; i < field_len; i++) {
        if (!mp_token_char((unsigned char)line[i])) return -1;
    }

    const char *val = colon + 1;
    const char *end = line + len;
    while (val < end && (*val == ' ' || *val == '\t')) val++;
    while (end > val && (end[-1] == ' ' || end[-1] == '\t')) end--;
    size_t val_len = (size_t)(end - val);

    if (field_len == 19 && strncasecmp(line, "Content-Disposition", 19) == 0) {
        if (s->have_disposition) return -1;
        /* Copy trimmed value to a NUL-terminated buffer for parameter parsing. */
        cwist_scratch_t val_s CWIST_SCRATCH_DEFER = {0};
        char *val_copy = (char *)cwist_scratch_alloc(&val_s, val_len + 1);
        if (!val_copy) return -1;
        if (val_len > 0) memcpy(val_copy, val, val_len);
        val_copy[val_len] = '\0';

        const char *disposition = val_copy;
        const char *semicolon = (const char *)memchr(disposition, ';', val_len);
        const char *type_end = semicolon ? semicolon : (val_copy + val_len);
        while (type_end > disposition && (type_end[-1] == ' ' || type_end[-1] == '\t')) {
            type_end--;
        }
        if ((size_t)(type_end - disposition) != 9 ||
            strncasecmp(disposition, "form-data", 9) != 0) {
            return -1;
        }

        char *ext_filename = NULL;
        int ext_rc = mp_disposition_param(val_copy, "filename*", &ext_filename);
        if (mp_disposition_param(val_copy, "name", &s->cur_name) < 0 ||
            mp_disposition_param(val_copy, "filename", &s->cur_filename) < 0 ||
            ext_rc < 0) {
            cwist_free(ext_filename);
            mp_stream_reset_part_meta(s);
            return -1;
        }
        if (ext_rc > 0) {
            char *decoded_ext = mp_decode_rfc5987(ext_filename);
            cwist_free(ext_filename);
            if (!decoded_ext) {
                mp_stream_reset_part_meta(s);
                return -1;
            }
            cwist_free(s->cur_filename);
            s->cur_filename = decoded_ext;
        }
        if (s->cur_filename) mp_sanitize_filename(s->cur_filename);
        if (cwist_full_gc_enabled()) {
            if (s->cur_name) cwist_gc_scope_disown(s->cur_name);
            if (s->cur_filename) cwist_gc_scope_disown(s->cur_filename);
        }
        s->have_disposition = true;
    } else if (field_len == 12 && strncasecmp(line, "Content-Type", 12) == 0) {
        if (s->have_content_type) return -1;
        if (val_len >= sizeof(s->cur_content_type)) return -1;
        if (val_len > 0) memcpy(s->cur_content_type, val, val_len);
        s->cur_content_type[val_len] = '\0';
        s->have_content_type = true;
    }
    return 0;
}

cwist_multipart_stream_t *cwist_multipart_stream_create(
    const char *content_type,
    const cwist_multipart_stream_callbacks_t *cbs,
    void *user_ctx,
    size_t max_part_headers_bytes,
    size_t max_parts) {
    if (!content_type) return NULL;

    const char *ct = content_type;
    while (*ct == ' ' || *ct == '\t') ct++;
    if (strncasecmp(ct, "multipart/", 10) != 0) return NULL;

    char *boundary = cwist_multipart_extract_boundary(content_type);
    if (!boundary) return NULL;

    size_t blen = strlen(boundary);
    if (blen == 0 || blen > 70) {
        cwist_free(boundary);
        return NULL;
    }

    cwist_multipart_stream_t *s =
        (cwist_multipart_stream_t *)cwist_alloc(sizeof(cwist_multipart_stream_t));
    if (!s) {
        cwist_free(boundary);
        return NULL;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(s);

    if (cbs) {
        s->cbs = *cbs;
    }
    s->user_ctx = user_ctx;

    s->crlf_boundary[0] = '\r';
    s->crlf_boundary[1] = '\n';
    s->crlf_boundary[2] = '-';
    s->crlf_boundary[3] = '-';
    memcpy(s->crlf_boundary + 4, boundary, blen);
    s->clen = blen + 4;
    s->crlf_boundary[s->clen] = '\0';
    cwist_free(boundary);

    mp_build_lps(s->crlf_boundary, s->clen, s->lps);

    /* Start in preamble with virtual "\r\n" already matched so a body beginning
     * directly with "--boundary" at offset 0 is accepted alongside bodies with
     * an RFC 2046 preamble before "\r\n--boundary". */
    s->state = MP_S_PREAMBLE;
    s->match_pos = 2;
    s->max_part_headers_bytes =
        max_part_headers_bytes ? max_part_headers_bytes : CWIST_MULTIPART_STREAM_DEFAULT_MAX_HEADERS;
    s->max_parts = max_parts ? max_parts : CWIST_MULTIPART_STREAM_DEFAULT_MAX_PARTS;
    return s;
}

int cwist_multipart_stream_feed(cwist_multipart_stream_t *s, const char *chunk, size_t len) {
    if (!s || s->failed) return -1;
    if (len == 0) return 0;
    if (!chunk) {
        s->failed = true;
        return -1;
    }

    size_t i = 0;
    while (i < len) {
        switch (s->state) {
            case MP_S_EPILOGUE:
                /* RFC 2046 section 5.1.1: ignore epilogue bytes after close delimiter. */
                return 0;

            case MP_S_PREAMBLE: {
                if (s->match_pos == 0) {
                    const char *hit = (const char *)memchr(chunk + i, '\r', len - i);
                    if (!hit) return 0;
                    i = (size_t)(hit - chunk) + 1;
                    s->match_pos = 1;
                    break;
                }
                char c = chunk[i++];
                while (s->match_pos > 0 && c != s->crlf_boundary[s->match_pos]) {
                    s->match_pos = s->lps[s->match_pos - 1];
                }
                if (c == s->crlf_boundary[s->match_pos]) {
                    s->match_pos++;
                    if (s->match_pos == s->clen) {
                        s->match_pos = 0;
                        s->state = MP_S_PREAMBLE_AFTER_BOUNDARY;
                        s->after_sub = MP_AFTER_START;
                        s->after_len = 0;
                    }
                }
                break;
            }

            case MP_S_PREAMBLE_AFTER_BOUNDARY: {
                char c = chunk[i++];
                switch (s->after_sub) {
                    case MP_AFTER_START:
                        if (c == '-') {
                            s->after_sub = MP_AFTER_DASH;
                        } else if (c == ' ' || c == '\t') {
                            s->after_sub = MP_AFTER_PAD;
                            s->after_len = 1;
                        } else if (c == '\r') {
                            s->after_sub = MP_AFTER_CR;
                        } else {
                            s->state = MP_S_PREAMBLE;
                            s->match_pos = 0;
                        }
                        break;
                    case MP_AFTER_DASH:
                        if (c == '-') {
                            s->state = MP_S_EPILOGUE;
                        } else {
                            s->state = MP_S_PREAMBLE;
                            s->match_pos = (c == '\r') ? 1u : 0u;
                        }
                        break;
                    case MP_AFTER_PAD:
                        if (c == ' ' || c == '\t') {
                            if (s->after_len < sizeof(s->after_buf) - 1) {
                                s->after_len++;
                            } else {
                                s->state = MP_S_PREAMBLE;
                                s->match_pos = 0;
                            }
                        } else if (c == '\r') {
                            s->after_sub = MP_AFTER_CR;
                        } else {
                            s->state = MP_S_PREAMBLE;
                            s->match_pos = 0;
                        }
                        break;
                    case MP_AFTER_CR:
                        if (c == '\n') {
                            if (mp_stream_begin_headers(s) != 0) return -1;
                        } else {
                            s->state = MP_S_PREAMBLE;
                            s->match_pos = (c == '\r') ? 1u : 0u;
                        }
                        break;
                }
                break;
            }

            case MP_S_HEADER: {
                char c = chunk[i++];
                if (c == '\0') {
                    s->failed = true;
                    return -1;
                }
                if (s->header_bytes_seen >= s->max_part_headers_bytes) {
                    s->failed = true;
                    return -1;
                }
                s->header_bytes_seen++;

                if (s->header_expect_lf) {
                    if (c != '\n') {
                        s->failed = true;
                        return -1;
                    }
                    s->header_expect_lf = false;
                    if (s->line_len == 0) {
                        if (!s->have_disposition || !s->cur_name) {
                            s->failed = true;
                            return -1;
                        }
                        if (s->cbs.on_part_begin) {
                            cwist_multipart_part_meta_t meta = {
                                .name = s->cur_name,
                                .filename = s->cur_filename,
                                .content_type = s->have_content_type ? s->cur_content_type : NULL,
                            };
                            if (s->cbs.on_part_begin(&meta, s->user_ctx) != 0) {
                                s->failed = true;
                                return -1;
                            }
                        }
                        s->state = MP_S_PART_DATA;
                        s->match_pos = 0;
                    } else {
                        s->line_buf[s->line_len] = '\0';
                        if (mp_stream_parse_header_line(s, s->line_buf, s->line_len) != 0) {
                            s->failed = true;
                            return -1;
                        }
                        s->line_len = 0;
                    }
                } else {
                    if (c == '\r') {
                        s->header_expect_lf = true;
                    } else if (c == '\n') {
                        s->failed = true;
                        return -1;
                    } else {
                        if (mp_stream_append_line_byte(s, c) != 0) return -1;
                    }
                }
                break;
            }

            case MP_S_PART_DATA: {
                if (s->match_pos == 0) {
                    const char *hit = (const char *)memchr(chunk + i, '\r', len - i);
                    size_t emit_len = hit ? (size_t)(hit - (chunk + i)) : (len - i);
                    if (emit_len > 0) {
                        if (mp_stream_emit_data(s, chunk + i, emit_len) != 0) return -1;
                        i += emit_len;
                    }
                    if (hit) {
                        i++;
                        s->match_pos = 1;
                    }
                    break;
                }
                char c = chunk[i++];
                while (s->match_pos > 0 && c != s->crlf_boundary[s->match_pos]) {
                    size_t old_pos = s->match_pos;
                    size_t new_pos = s->lps[old_pos - 1];
                    if (mp_stream_emit_data(s, s->crlf_boundary, old_pos - new_pos) != 0) {
                        return -1;
                    }
                    s->match_pos = new_pos;
                }
                if (c == s->crlf_boundary[s->match_pos]) {
                    s->match_pos++;
                    if (s->match_pos == s->clen) {
                        s->match_pos = 0;
                        s->state = MP_S_DATA_AFTER_BOUNDARY;
                        s->after_sub = MP_AFTER_START;
                        s->after_len = 0;
                    }
                } else {
                    if (mp_stream_emit_data(s, &c, 1) != 0) return -1;
                }
                break;
            }

            case MP_S_DATA_AFTER_BOUNDARY: {
                char c = chunk[i++];
                switch (s->after_sub) {
                    case MP_AFTER_START:
                        if (c == '-') {
                            s->after_buf[0] = '-';
                            s->after_len = 1;
                            s->after_sub = MP_AFTER_DASH;
                        } else if (c == ' ' || c == '\t') {
                            s->after_buf[0] = c;
                            s->after_len = 1;
                            s->after_sub = MP_AFTER_PAD;
                        } else if (c == '\r') {
                            s->after_buf[0] = '\r';
                            s->after_len = 1;
                            s->after_sub = MP_AFTER_CR;
                        } else {
                            if (mp_stream_emit_data(s, s->crlf_boundary, s->clen) != 0) return -1;
                            if (mp_stream_emit_data(s, &c, 1) != 0) return -1;
                            s->state = MP_S_PART_DATA;
                            s->match_pos = 0;
                        }
                        break;
                    case MP_AFTER_DASH:
                        if (c == '-') {
                            if (mp_stream_end_part(s) != 0) return -1;
                            s->state = MP_S_EPILOGUE;
                        } else {
                            if (mp_stream_emit_data(s, s->crlf_boundary, s->clen) != 0) return -1;
                            if (mp_stream_emit_data(s, s->after_buf, s->after_len) != 0) return -1;
                            s->state = MP_S_PART_DATA;
                            if (c == '\r') {
                                s->match_pos = 1;
                            } else {
                                s->match_pos = 0;
                                if (mp_stream_emit_data(s, &c, 1) != 0) return -1;
                            }
                        }
                        break;
                    case MP_AFTER_PAD:
                        if (c == ' ' || c == '\t') {
                            if (s->after_len < sizeof(s->after_buf) - 1) {
                                s->after_buf[s->after_len++] = c;
                            } else {
                                if (mp_stream_emit_data(s, s->crlf_boundary, s->clen) != 0) {
                                    return -1;
                                }
                                if (mp_stream_emit_data(s, s->after_buf, s->after_len) != 0) {
                                    return -1;
                                }
                                if (mp_stream_emit_data(s, &c, 1) != 0) return -1;
                                s->state = MP_S_PART_DATA;
                                s->match_pos = 0;
                            }
                        } else if (c == '\r') {
                            s->after_buf[s->after_len++] = '\r';
                            s->after_sub = MP_AFTER_CR;
                        } else {
                            if (mp_stream_emit_data(s, s->crlf_boundary, s->clen) != 0) return -1;
                            if (mp_stream_emit_data(s, s->after_buf, s->after_len) != 0) return -1;
                            if (mp_stream_emit_data(s, &c, 1) != 0) return -1;
                            s->state = MP_S_PART_DATA;
                            s->match_pos = 0;
                        }
                        break;
                    case MP_AFTER_CR:
                        if (c == '\n') {
                            if (mp_stream_end_part(s) != 0) return -1;
                            if (mp_stream_begin_headers(s) != 0) return -1;
                        } else {
                            if (mp_stream_emit_data(s, s->crlf_boundary, s->clen) != 0) return -1;
                            if (mp_stream_emit_data(s, s->after_buf, s->after_len) != 0) return -1;
                            s->state = MP_S_PART_DATA;
                            if (c == '\r') {
                                s->match_pos = 1;
                            } else {
                                s->match_pos = 0;
                                if (mp_stream_emit_data(s, &c, 1) != 0) return -1;
                            }
                        }
                        break;
                }
                break;
            }
        }
    }
    return 0;
}

int cwist_multipart_stream_finish(cwist_multipart_stream_t *s) {
    if (!s || s->failed || s->state != MP_S_EPILOGUE) return -1;
    return 0;
}

void cwist_multipart_stream_destroy(cwist_multipart_stream_t *s) {
    if (!s) return;
    mp_stream_reset_part_meta(s);
    cwist_free(s->line_buf);
    cwist_free(s);
}
