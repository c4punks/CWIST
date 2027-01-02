/** @file waf.c @brief Bounded, case-insensitive WAF-lite checks. */
#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/waf.h>
#include <cwist/net/http/http.h>
#include <cwist/net/http/multipart.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <string.h>
#include <strings.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>

/** @brief Lowercase an ASCII letter, leaving all other bytes unchanged.
 * @param c Input byte.
 * @return The lowercase equivalent of @p c for 'A'..'Z', otherwise @p c. */
static unsigned char ascii_lower(unsigned char c) {
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : c;
}

/* Signature scanning runs a single Aho-Corasick pass over the input instead
 * of re-probing every rule at every byte: the automaton is built once from
 * the pattern set (dense 128-entry transitions cover the lowered ASCII
 * alphabet; failure edges are folded in at build time, so the hot loop is
 * one table index per byte) and matching cost stays O(input length)
 * regardless of how many signatures are registered. */
typedef struct {
    const char *text;
    size_t length;
} waf_signature;

/* Matching runs on a normalized view of the input (see cwist_waf_is_safe()):
 * runs of whitespace and SQL block comments read as one space, so these
 * single-space signatures also cover "union  select", "UNION\tSELECT" and
 * "union/x x/select" variants (#1509). */
static const waf_signature waf_signatures[] = {{"<script", 7},
                                               {"</script", 8},
                                               {"javascript:", 11},
                                               {"vbscript:", 9},
                                               {"union select", 12},
                                               {"union all select", 16},
                                               {"drop table", 10},
                                               {"insert into", 11},
                                               {"delete from", 11},
                                               {" or 1=1", 7},
                                               {" and 1=1", 8},
                                               /* Quote-led tautologies: 'or 1=1, x' OR '1'='1 */
                                               {"'or 1=1", 7},
                                               {"'and 1=1", 8},
                                               {"\"or 1=1", 7},
                                               {"' or '1'='1", 11},
                                               {"'or '1'='1", 10},
                                               {"' or 'a'='a", 11},
                                               {"\" or \"1\"=\"1", 11},
                                               /* XSS event handlers */
                                               {"onerror=", 8},
                                               {"onload=", 7},
                                               {"onmouseover=", 12},
                                               {"onfocus=", 8},
                                               /* Path traversal */
                                               {"../", 3},
                                               {"..\\", 3},
                                               /* Command injection */
                                               {";cat ", 5},
                                               {"; cat ", 6},
                                               {"|cat ", 5},
                                               {";sh ", 4},
                                               {"|sh ", 4},
                                               {";bash ", 6},
                                               {"$(", 2},
                                               {"`cat ", 5},
                                               {"`id`", 4},
                                               {"`sh ", 4},
                                               {"`bash ", 6},
                                               {"`whoami`", 8},
                                               {"`uname", 6},
                                               {"`curl ", 6},
                                               {"`wget ", 6},
                                               /* SSTI */
                                               {"{{", 2},
                                               {"${", 2}};

#define WAF_MAX_PATTERNS 64
#define WAF_MAX_CUSTOM_RULES 256
#define WAF_MAX_RULE_LEN 256
#define WAF_MAX_TEXT 4096
#define WAF_ALPHABET 128

typedef struct {
    char *text;
    size_t length;
} waf_custom_rule;

static waf_custom_rule waf_custom_rules[WAF_MAX_CUSTOM_RULES];
static size_t waf_custom_count = 0;

static uint16_t waf_goto[WAF_MAX_TEXT][WAF_ALPHABET];
static uint16_t waf_fail[WAF_MAX_TEXT];
static bool waf_out[WAF_MAX_TEXT];
static uint16_t waf_states;
static bool waf_built = false;
static pthread_rwlock_t waf_rwlock = PTHREAD_RWLOCK_INITIALIZER;
static atomic_bool waf_audit_mode = false;

static void waf_insert_pattern_locked(const char *text, size_t length) {
    uint16_t s = 0;
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (c >= WAF_ALPHABET) return;
        if (waf_goto[s][c] == 0) {
            if (waf_states >= WAF_MAX_TEXT) return;
            waf_goto[s][c] = waf_states++;
        }
        s = waf_goto[s][c];
    }
    waf_out[s] = true;
}

/** @brief Build the Aho-Corasick automaton from built-in and custom signatures.
 *
 * Caller must hold @c waf_rwlock for writing. Inserts every signature into the
 * goto table, then computes BFS failure links and folds them into the goto
 * table so the scan loop is a single table index per byte. */
static void waf_build_locked(void) {
    uint16_t queue[WAF_MAX_TEXT];
    memset(waf_goto, 0, sizeof(waf_goto));
    memset(waf_fail, 0, sizeof(waf_fail));
    memset(waf_out, 0, sizeof(waf_out));
    waf_states = 1; /* state 0: root */

    for (size_t rule = 0; rule < sizeof(waf_signatures) / sizeof(waf_signatures[0]); ++rule) {
        waf_insert_pattern_locked(waf_signatures[rule].text, waf_signatures[rule].length);
    }
    for (size_t rule = 0; rule < waf_custom_count; ++rule) {
        waf_insert_pattern_locked(waf_custom_rules[rule].text, waf_custom_rules[rule].length);
    }

    /* BFS failure links, then fold them into the goto table so the scan
     * loop never walks the fail chain per byte. */
    size_t qh = 0, qt = 0;
    for (unsigned c = 0; c < WAF_ALPHABET; ++c) {
        if (waf_goto[0][c]) queue[qt++] = waf_goto[0][c];
    }
    while (qh < qt) {
        uint16_t r = queue[qh++];
        if (waf_out[waf_fail[r]]) waf_out[r] = true;
        for (unsigned c = 0; c < WAF_ALPHABET; ++c) {
            uint16_t s = waf_goto[r][c];
            if (s) {
                queue[qt++] = s;
                uint16_t f = waf_fail[r];
                while (f && waf_goto[f][c] == 0) f = waf_fail[f];
                waf_fail[s] = waf_goto[f][c];
            } else {
                waf_goto[r][c] = waf_goto[waf_fail[r]][c];
            }
        }
    }
    waf_built = true;
}

int cwist_waf_add_rule(const char *pattern) {
    if (!pattern || pattern[0] == '\0') return -1;

    char norm[WAF_MAX_RULE_LEN + 1];
    size_t norm_len = 0;
    bool last_space = false;
    for (size_t i = 0; pattern[i] != '\0'; ++i) {
        unsigned char c = (unsigned char)pattern[i];
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
        if (c < 0x20U || c >= WAF_ALPHABET) return -1;
        if (c == ' ') {
            if (last_space) continue;
            last_space = true;
        } else {
            last_space = false;
        }
        if (norm_len >= WAF_MAX_RULE_LEN) return -1;
        norm[norm_len++] = (char)ascii_lower(c);
    }
    if (norm_len == 0) return -1;
    norm[norm_len] = '\0';

    pthread_rwlock_wrlock(&waf_rwlock);
    for (size_t i = 0; i < sizeof(waf_signatures) / sizeof(waf_signatures[0]); ++i) {
        if (waf_signatures[i].length == norm_len &&
            memcmp(waf_signatures[i].text, norm, norm_len) == 0) {
            pthread_rwlock_unlock(&waf_rwlock);
            return 0;
        }
    }
    for (size_t i = 0; i < waf_custom_count; ++i) {
        if (waf_custom_rules[i].length == norm_len &&
            memcmp(waf_custom_rules[i].text, norm, norm_len) == 0) {
            pthread_rwlock_unlock(&waf_rwlock);
            return 0;
        }
    }
    if (waf_custom_count >= WAF_MAX_CUSTOM_RULES) {
        pthread_rwlock_unlock(&waf_rwlock);
        return -1;
    }
    if (!waf_built) waf_build_locked();
    if ((size_t)waf_states + norm_len >= WAF_MAX_TEXT) {
        pthread_rwlock_unlock(&waf_rwlock);
        return -1;
    }

    char *copy = (char *)cwist_alloc(norm_len + 1);
    if (!copy) {
        pthread_rwlock_unlock(&waf_rwlock);
        return -1;
    }
    memcpy(copy, norm, norm_len + 1);
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(copy);

    waf_custom_rules[waf_custom_count].text = copy;
    waf_custom_rules[waf_custom_count].length = norm_len;
    waf_custom_count++;
    waf_build_locked();
    pthread_rwlock_unlock(&waf_rwlock);
    return 0;
}

void cwist_waf_set_audit_mode(bool audit_only) {
    atomic_store_explicit(&waf_audit_mode, audit_only, memory_order_release);
}

/** @brief Run one Aho-Corasick pass over @p input.
 *
 * When @p strip_block_comments is false, SQL comments are scanned verbatim so
 * unclosed or closed comments cannot hide hostile signatures or control bytes.
 * When @p strip_block_comments is true, SQL block comments collapse to a single
 * space (either nesting or non-nesting per @p nested_block_comments), while
 * MySQL executable comments still have their body scanned and their matching
 * closing delimiter collapsed to a space. When @p strip_line_comments is also
 * true, single-line comments ('--' and '#') collapse to a single space. */
static bool waf_scan(const char *input, size_t length, bool strip_block_comments,
                     bool nested_block_comments, bool strip_line_comments) {
    uint16_t s = 0;
    size_t comment_depth = 0;
    size_t exec_comment_depth = 0;
    bool in_line_comment = false;
    bool last_space = false;
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)input[i];
        if (c == 0 || (c < 0x20U && c != '\t' && c != '\n' && c != '\r')) return false;
        if (strip_block_comments || strip_line_comments) {
            if (in_line_comment) {
                if (c == '\n' || c == '\r') {
                    in_line_comment = false;
                    c = ' ';
                } else {
                    continue;
                }
            } else if (comment_depth > 0) {
                if (nested_block_comments && c == '/' && i + 1 < length && input[i + 1] == '*') {
                    ++comment_depth;
                    ++i;
                } else if (c == '*' && i + 1 < length && input[i + 1] == '/') {
                    --comment_depth;
                    ++i;
                }
                continue;
            } else if (strip_block_comments && c == '/' && i + 1 < length && input[i + 1] == '*') {
                ++i;
                if (i + 1 < length && input[i + 1] == '!') {
                    /* MySQL runs the body of a version comment: scan it. */
                    ++i;
                    while (i + 1 < length && input[i + 1] >= '0' && input[i + 1] <= '9') ++i;
                    ++exec_comment_depth;
                } else {
                    comment_depth = 1;
                }
                c = ' ';
            } else if (strip_block_comments && exec_comment_depth > 0 && c == '*' &&
                       i + 1 < length && input[i + 1] == '/') {
                --exec_comment_depth;
                ++i;
                c = ' ';
            } else if (strip_line_comments && c == '-' && i + 1 < length && input[i + 1] == '-') {
                in_line_comment = true;
                ++i;
                c = ' ';
            } else if (strip_line_comments && c == '#') {
                in_line_comment = true;
                c = ' ';
            }
        }
        if (c == '\t' || c == '\n' || c == '\r') {
            c = ' ';
        }
        if (c == ' ') {
            if (last_space) continue;
            last_space = true;
        } else {
            last_space = false;
        }
        /* Bytes outside ASCII cannot be part of any signature; resetting
         * keeps matching identical to the old per-position compare. */
        if (c >= WAF_ALPHABET) {
            s = 0;
            continue;
        }
        s = waf_goto[s][ascii_lower(c)];
        if (waf_out[s]) return false;
    }
    return true;
}

/** @brief Check whether a byte string is free of hostile signatures.
 *
 * Scans @p input (O(length) per pass) through the case-insensitive Aho-Corasick
 * automaton, which is built lazily on first call. Matching is ASCII-only:
 * bytes at or above 0x80 reset the automaton state, and control bytes other
 * than tab, newline, and carriage return are rejected outright.
 *
 * The first pass scans the raw whitespace-normalized stream so neither closed
 * nor unclosed SQL block comments can hide content. Subsequent passes collapse
 * SQL block comments (both nesting and non-nesting) with and without '--'/'#'
 * line-comment skipping (#1509, #1834), while scanning the body of MySQL
 * executable comments (slash star bang, optional version digits).
 *
 * @param input Byte string to scan; may be NULL.
 * @param length Number of bytes to scan.
 * @return true if the input is safe in all passes, false if a signature or
 *         disallowed control byte is found. NULL input is considered safe. */
bool cwist_waf_is_safe(const char *input, size_t length) {
    if (!input) return true;
    pthread_rwlock_rdlock(&waf_rwlock);
    if (!waf_built) {
        pthread_rwlock_unlock(&waf_rwlock);
        pthread_rwlock_wrlock(&waf_rwlock);
        if (!waf_built) waf_build_locked();
        pthread_rwlock_unlock(&waf_rwlock);
        pthread_rwlock_rdlock(&waf_rwlock);
    }
    bool safe = waf_scan(input, length, false, false, false) &&
                waf_scan(input, length, true, true, true) &&
                waf_scan(input, length, true, false, true) &&
                waf_scan(input, length, true, true, false) &&
                waf_scan(input, length, true, false, false);
    pthread_rwlock_unlock(&waf_rwlock);
    return safe;
}

/** @brief Escape HTML-special characters in a NUL-terminated string.
 *
 * Replaces '&', '<', '>', '"', and '\'' with their HTML entity equivalents
 * and returns a newly allocated buffer holding the escaped text.
 *
 * @param input Input string; may be NULL.
 * @return Newly allocated, NUL-terminated escaped string that the caller
 *         owns and must free with cwist_free, or NULL if @p input is NULL,
 *         on allocation failure, or on size overflow. */
char *cwist_sanitize_html(const char *input) {
    if (!input) return NULL;
    size_t length = strlen(input), extra = 0;
    for (size_t i = 0; i < length; ++i) {
        switch (input[i]) {
            case '&': extra += 4; break;
            case '<':
            case '>': extra += 3; break;
            case '"': extra += 5; break;
            case '\'': extra += 4; break;
            default: break;
        }
    }
    if (length > SIZE_MAX - extra - 1) return NULL;
    char *output = cwist_alloc(length + extra + 1);
    if (!output) return NULL;
    size_t out = 0;
    for (size_t i = 0; i < length; ++i) {
        const char *replacement = NULL;
        switch (input[i]) {
            case '&': replacement = "&amp;"; break;
            case '<': replacement = "&lt;"; break;
            case '>': replacement = "&gt;"; break;
            case '"': replacement = "&quot;"; break;
            case '\'': replacement = "&#39;"; break;
            default: break;
        }
        if (replacement) {
            size_t n = strlen(replacement);
            memcpy(output + out, replacement, n);
            out += n;
        } else
            output[out++] = input[i];
    }
    output[out] = '\0';
    return output;
}

static int waf_hex(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

#define WAF_MAX_URL_DECODE_PASSES 3
#define WAF_AUDIT_PATH_MAX 512

static bool waf_text_safe(const char *data, size_t len);

static bool waf_url_safe(const cwist_sstring *input, bool plus_is_space) {
    if (!input || !input->data) return true;
    const char *data = input->data;
    size_t len = input->size;
    if (!memchr(data, '%', len) && !(plus_is_space && memchr(data, '+', len)))
        return waf_text_safe(data, len);

    /* Pass 0: strict decoding rejects malformed '%' escapes in raw URL input. */
    char *cur = (char *)cwist_alloc(len + 1);
    if (!cur) return false;
    size_t cur_len = 0;
    for (size_t i = 0; i < len;) {
        if (data[i] == '%') {
            if (i + 2 >= len) {
                cwist_free(cur);
                return false;
            }
            int hi = waf_hex((unsigned char)data[i + 1]);
            int lo = waf_hex((unsigned char)data[i + 2]);
            if (hi < 0 || lo < 0) {
                cwist_free(cur);
                return false;
            }
            cur[cur_len++] = (char)((hi << 4) | lo);
            i += 3;
        } else {
            cur[cur_len++] = plus_is_space && data[i] == '+' ? ' ' : data[i];
            i++;
        }
    }
    if (!waf_text_safe(cur, cur_len)) {
        cwist_free(cur);
        return false;
    }

    /* Subsequent passes decode nested percent-encoding leniently until stable
     * (so legitimate decoded literals such as "100% off" are not rejected). */
    for (int pass = 1; pass < WAF_MAX_URL_DECODE_PASSES; ++pass) {
        if (!memchr(cur, '%', cur_len) && !(plus_is_space && memchr(cur, '+', cur_len))) break;
        char *next = (char *)cwist_alloc(cur_len + 1);
        if (!next) {
            cwist_free(cur);
            return false;
        }
        size_t out = 0;
        bool changed = false;
        for (size_t i = 0; i < cur_len;) {
            if (cur[i] == '%' && i + 2 < cur_len) {
                int hi = waf_hex((unsigned char)cur[i + 1]);
                int lo = waf_hex((unsigned char)cur[i + 2]);
                if (hi >= 0 && lo >= 0) {
                    next[out++] = (char)((hi << 4) | lo);
                    i += 3;
                    changed = true;
                    continue;
                }
            }
            if (plus_is_space && cur[i] == '+') {
                next[out++] = ' ';
                changed = true;
            } else {
                next[out++] = cur[i];
            }
            i++;
        }
        if (!changed) {
            cwist_free(next);
            break;
        }
        cwist_free(cur);
        cur = next;
        cur_len = out;
        if (!waf_text_safe(cur, cur_len)) {
            cwist_free(cur);
            return false;
        }
    }
    cwist_free(cur);
    return true;
}

/** @brief Screen a lenient URL-decoded view (up to 3 passes) without rejecting literal '%'. */
static bool waf_url_lenient_safe(const char *data, size_t len, bool plus_is_space) {
    if (!data) return true;
    const char *cur = data;
    size_t cur_len = len;
    char *owned = NULL;
    bool safe = true;

    for (int pass = 0; pass < WAF_MAX_URL_DECODE_PASSES; ++pass) {
        if (!memchr(cur, '%', cur_len) && !(plus_is_space && memchr(cur, '+', cur_len))) break;
        char *next = (char *)cwist_alloc(cur_len + 1);
        if (!next) {
            safe = false;
            break;
        }
        size_t out = 0;
        bool changed = false;
        for (size_t i = 0; i < cur_len;) {
            if (cur[i] == '%' && i + 2 < cur_len) {
                int hi = waf_hex((unsigned char)cur[i + 1]);
                int lo = waf_hex((unsigned char)cur[i + 2]);
                if (hi >= 0 && lo >= 0) {
                    next[out++] = (char)((hi << 4) | lo);
                    i += 3;
                    changed = true;
                    continue;
                }
            }
            if (plus_is_space && cur[i] == '+') {
                next[out++] = ' ';
                changed = true;
            } else {
                next[out++] = cur[i];
            }
            i++;
        }
        if (!changed) {
            cwist_free(next);
            break;
        }
        cwist_free(owned);
        owned = next;
        cur = owned;
        cur_len = out;
        if (!waf_text_safe(cur, cur_len)) {
            safe = false;
            break;
        }
    }
    cwist_free(owned);
    return safe;
}

static bool waf_header_value_inspected(const char *name) {
    return name && (strcasecmp(name, "User-Agent") == 0 || strcasecmp(name, "Referer") == 0 ||
                    strcasecmp(name, "X-Forwarded-For") == 0 || strcasecmp(name, "Cookie") == 0 ||
                    strcasecmp(name, "Origin") == 0 || strcasecmp(name, "Host") == 0 ||
                    strcasecmp(name, "X-Original-URL") == 0 ||
                    strcasecmp(name, "X-Rewrite-URL") == 0);
}

static bool waf_header_plus_is_space(const char *name) {
    return name && (strcasecmp(name, "Referer") == 0 || strcasecmp(name, "Cookie") == 0 ||
                    strcasecmp(name, "X-Original-URL") == 0 ||
                    strcasecmp(name, "X-Rewrite-URL") == 0);
}

static bool waf_headers_safe(const cwist_http_header_node *header) {
    for (; header; header = header->next) {
        if (header->key && !cwist_waf_is_safe(header->key->data, header->key->size)) return false;
        if (header->key && header->value && waf_header_value_inspected(header->key->data)) {
            if (!cwist_waf_is_safe(header->value->data, header->value->size) ||
                !waf_url_lenient_safe(header->value->data, header->value->size,
                                      waf_header_plus_is_space(header->key->data))) {
                return false;
            }
        }
    }
    return true;
}

/** @brief Compare the media type of a Content-Type value (before ';').
 * @param ct Content-Type header value.
 * @param type Lowercase media type to compare with.
 * @return true when @p ct names @p type, ignoring leading/trailing OWS, case, and parameters. */
static bool waf_media_is(const char *ct, const char *type) {
    if (!ct || !type) return false;
    while (*ct == ' ' || *ct == '\t') ct++;
    size_t n = strlen(type);
    if (strncasecmp(ct, type, n) != 0) return false;
    const char *p = ct + n;
    while (*p == ' ' || *p == '\t') p++;
    return *p == '\0' || *p == ';';
}

/** @brief Decide whether a body of this Content-Type is scanned by the WAF.
 *
 * Every body is scanned unless its media type is positively known to be
 * opaque binary (images, audio, video, fonts, archives, protobuf/gRPC,
 * octet-stream, ...). Those are handed to the handler unchanged, like Drogon
 * does; their size is bounded by the body limit, not by the WAF. Unknown
 * types such as application/x-json or application/yaml are scanned, since
 * handlers commonly parse the body without checking Content-Type (#1509).
 *
 * @param ct Content-Type header value, or NULL.
 * @return true when the body should be scanned as text. */
static bool waf_body_is_text(const char *ct) {
    if (!ct) return true;
    while (*ct == ' ' || *ct == '\t') ct++;
    if (*ct == '\0') return true;
    const char *end = strchr(ct, ';');
    size_t len = end ? (size_t)(end - ct) : strlen(ct);
    while (len > 0 && (ct[len - 1] == ' ' || ct[len - 1] == '\t')) len--;
    /* Structured-syntax suffixes that are text win over a binary prefix. */
    if ((len > 5 && strncasecmp(ct + len - 5, "+json", 5) == 0) ||
        (len > 4 && strncasecmp(ct + len - 4, "+xml", 4) == 0))
        return true;
    static const char *const binary_prefixes[] = {
        "image/", "audio/", "video/", "font/", "model/", "application/grpc",
        "application/vnd.ms-", "application/vnd.openxmlformats-",
        "application/vnd.oasis.opendocument."};
    for (size_t i = 0; i < sizeof(binary_prefixes) / sizeof(binary_prefixes[0]); ++i) {
        size_t n = strlen(binary_prefixes[i]);
        if (len >= n && strncasecmp(ct, binary_prefixes[i], n) == 0) return false;
    }
    static const char *const binary_types[] = {
        "application/octet-stream", "application/pdf", "application/zip",
        "application/gzip", "application/x-gzip", "application/x-tar",
        "application/x-bzip2", "application/x-xz", "application/x-7z-compressed",
        "application/zstd", "application/x-rar-compressed", "application/vnd.rar",
        "application/java-archive", "application/wasm", "application/protobuf",
        "application/x-protobuf", "application/x-protobuffer", "application/vnd.google.protobuf",
        "application/msgpack", "application/x-msgpack", "application/cbor",
        "application/x-sqlite3", "application/ogg", "application/x-shockwave-flash"};
    for (size_t i = 0; i < sizeof(binary_types) / sizeof(binary_types[0]); ++i)
        if (waf_media_is(ct, binary_types[i])) return false;
    return true;
}

/** @brief Scan @p data again with JSON string escapes decoded (#1509).
 *
 * cJSON hands handlers decoded strings, so "\u003cscript>" must be screened
 * as "<script>". Decoded NUL (\u0000) is rejected like raw NUL bytes; other
 * decoded control characters read as a space (the raw text is scanned
 * separately); code points at or above 0x80 read as a non-ASCII byte, which
 * cannot be part of a signature.
 *
 * @param data Text body bytes.
 * @param len Number of bytes in @p data.
 * @return true when the decoded view is safe (or there is nothing to decode). */
static bool waf_json_unescaped_safe(const char *data, size_t len) {
    if (!data || !memchr(data, '\\', len)) return true;
    char *decoded = (char *)cwist_alloc(len + 1);
    if (!decoded) return false;
    size_t out = 0;
    for (size_t i = 0; i < len; ++i) {
        char c = data[i];
        if (c != '\\' || i + 1 >= len) {
            decoded[out++] = c;
            continue;
        }
        char e = data[i + 1];
        if (e == 'u' && i + 5 < len) {
            int h0 = waf_hex((unsigned char)data[i + 2]), h1 = waf_hex((unsigned char)data[i + 3]);
            int h2 = waf_hex((unsigned char)data[i + 4]), h3 = waf_hex((unsigned char)data[i + 5]);
            if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
                unsigned cp = (unsigned)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                if (cp == 0) {
                    cwist_free(decoded);
                    return false;
                }
                decoded[out++] = cp >= 0x80 ? (char)0x80 : cp < 0x20 ? ' ' : (char)cp;
                i += 5;
                continue;
            }
        }
        switch (e) {
            case '"':
            case '\\':
            case '/': decoded[out++] = e; i++; continue;
            case 'b':
            case 'f':
            case 'n':
            case 'r':
            case 't': decoded[out++] = ' '; i++; continue;
            default: decoded[out++] = c; continue;
        }
    }
    bool safe = cwist_waf_is_safe(decoded, out);
    cwist_free(decoded);
    return safe;
}

/** @brief Scan a text body raw and with JSON escapes decoded. */
static bool waf_text_safe(const char *data, size_t len) {
    return cwist_waf_is_safe(data, len) && waf_json_unescaped_safe(data, len);
}

/** @brief Screen a multipart/form-data body part by part.
 *
 * Part names and file names are always scanned. Part contents are scanned for
 * form fields (no filename or empty filename) and for file parts whose
 * Content-Type is omitted (defaulting to text/plain per RFC 7578) or is text
 * or structured text (e.g. HTML, JSON, SVG), while opaque binary file uploads
 * pass unchanged. A body that does not parse as multipart is rejected.
 *
 * @param body Request body.
 * @param ct Content-Type header value carrying the boundary.
 * @return true when every scanned piece is safe. */
static bool waf_multipart_safe(const cwist_sstring *body, const char *ct) {
    if (!body || !body->data || body->size == 0) return true;
    char *boundary = cwist_multipart_extract_boundary(ct);
    if (!boundary) return false;
    cwist_multipart_result *mp = cwist_multipart_parse(body->data, body->size, boundary);
    cwist_free(boundary);
    if (!mp) return false;
    bool safe = true;
    for (cwist_multipart_field *f = mp->fields; f && safe; f = f->next) {
        if (f->name && !cwist_waf_is_safe(f->name, strlen(f->name))) safe = false;
        if (safe && f->filename && !cwist_waf_is_safe(f->filename, strlen(f->filename)))
            safe = false;
        if (safe &&
            (!f->filename || f->filename[0] == '\0' || waf_body_is_text(f->content_type)) &&
            (!waf_text_safe(f->data, f->data_len) ||
             !waf_url_lenient_safe(f->data, f->data_len, true)))
            safe = false;
    }
    cwist_multipart_result_destroy(mp);
    return safe;
}

/** @brief Retrieve the sole Content-Type header, rejecting duplicates.
 * @param headers Request header list.
 * @param out_ct Receives the Content-Type value or NULL when absent.
 * @return false when multiple Content-Type headers are present. */
static bool waf_single_content_type(const cwist_http_header_node *headers, const char **out_ct) {
    const char *ct = NULL;
    for (const cwist_http_header_node *h = headers; h; h = h->next) {
        if (h->key && h->key->data && strcasecmp(h->key->data, "Content-Type") == 0) {
            if (ct != NULL) return false;
            ct = (h->value && h->value->data) ? h->value->data : "";
        }
    }
    *out_ct = ct;
    return true;
}

/** @brief Screen the request body according to its Content-Type.
 * @param req Request whose body is screened.
 * @return true when the body is safe or is opaque binary content. */
static bool waf_body_safe(const cwist_http_request *req) {
    const char *ct = NULL;
    if (!waf_single_content_type(req->headers, &ct)) return false;
    if (!req->body || !req->body->data || req->body->size == 0) return true;
    if (ct && waf_media_is(ct, "application/x-www-form-urlencoded"))
        return waf_url_safe(req->body, true) && waf_text_safe(req->body->data, req->body->size);
    if (ct && waf_media_is(ct, "multipart/form-data")) return waf_multipart_safe(req->body, ct);
    if (waf_body_is_text(ct))
        return waf_text_safe(req->body->data, req->body->size) &&
               waf_url_lenient_safe(req->body->data, req->body->size, true);
    return true;
}

/** @brief Middleware handler that screens a request with the WAF checks.
 *
 * Decodes path, query, and form-body URL encoding before scanning. Header
 * names are screened without rejecting generic header values such as Accept.
 * Text bodies are scanned, multipart bodies are scanned per part (names, file
 * names, text fields), and opaque binary bodies are not scanned.
 * If any part fails, the response is set to HTTP 400 with a fixed body and
 * the next handler is not invoked; otherwise the request is passed through.
 *
 * @param req Request to screen; NULL is treated as safe for its fields.
 * @param res Response to fill when the request is rejected.
 * @param next Next handler in the chain, invoked when the request passes. */
static void waf_audit_log_path(const char *path, size_t len) {
    fputs("[CWIST][WAF][AUDIT] suspicious request flagged on ", stderr);
    if (!path) {
        fputs("-\n", stderr);
        return;
    }
    size_t limit = len > WAF_AUDIT_PATH_MAX ? WAF_AUDIT_PATH_MAX : len;
    for (size_t i = 0; i < limit; ++i) {
        unsigned char c = (unsigned char)path[i];
        if (c < 0x20U || c == 0x7fU) {
            fprintf(stderr, "\\x%02x", c);
        } else {
            fputc(c, stderr);
        }
    }
    if (len > limit) fputs("...", stderr);
    fputc('\n', stderr);
}

static void waf_handler(cwist_http_request *req, cwist_http_response *res,
                        cwist_handler_func next) {
    bool safe = req && waf_url_safe(req->path, false) && waf_url_safe(req->query, true) &&
                waf_body_safe(req) && waf_headers_safe(req->headers);
    if (!safe) {
        if (atomic_load_explicit(&waf_audit_mode, memory_order_acquire)) {
            if (req && req->path && req->path->data) {
                waf_audit_log_path(req->path->data, req->path->size);
            } else {
                waf_audit_log_path(NULL, 0);
            }
            if (res) {
                cwist_error_t err = cwist_http_header_add(&res->headers, "X-WAF-Audit", "flagged");
                cwist_error_dispose(&err);
            }
            if (next) next(req, res);
            return;
        }
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        cwist_sstring_assign(res->body, "Request rejected by WAF");
        return;
    }
    if (next) next(req, res);
}

/** @brief Construct the WAF-lite middleware.
 * @return A middleware function that screens each request with the
 *         signature-based WAF checks before invoking the next handler. */
cwist_middleware_func cwist_mw_waf_lite(void) {
    return waf_handler;
}
