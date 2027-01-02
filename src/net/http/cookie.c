/**
 * @file cookie.c
 * @brief HTTP cookie parsing and construction helpers.
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/net/http/cookie.h>
#include <cwist/core/mem/alloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>

/**
 * @brief Add a Set-Cookie header. cwist_http_header_add() reports a failed
 *        allocation on the JSON error channel (err_i16 stays 0), so the
 *        result is checked with cwist_error_is_ok() and then released.
 * @return 0 on success, -1 on failure.
 */
static int add_set_cookie(cwist_http_response *res, const char *value) {
    cwist_error_t err = cwist_http_header_add(&res->headers, "Set-Cookie", value);
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    return ok ? 0 : -1;
}

/* URL-safe cookie characters: unreserved + !#$%&'()*+-./:<>?@[]^_`{|}~ */
static int needs_url_encode(char c) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
        c == '_' || c == '.' || c == '~') {
        return 0;
    }
    return 1;
}

static const char cookie_hex_upper[16] = "0123456789ABCDEF";

static const signed char cookie_hex_val[256] = {
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
     0,  1,  2,  3,  4,  5,  6,  7,  8,  9, -1, -1, -1, -1, -1, -1,
    -1, 10, 11, 12, 13, 14, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, 10, 11, 12, 13, 14, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
};

char *cwist_cookie_encode(const char *value) {
    if (!value) return NULL;
    size_t len = strlen(value);
    if (len > (SIZE_MAX - 1) / 3) return NULL;
    size_t max = len * 3 + 1;
    char *out = cwist_alloc(max);
    if (!out) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)value[i];
        if (needs_url_encode((char)c)) {
            out[j++] = '%';
            out[j++] = cookie_hex_upper[c >> 4];
            out[j++] = cookie_hex_upper[c & 0x0F];
        } else {
            out[j++] = (char)c;
        }
    }
    out[j] = '\0';
    return out;
}

int cwist_cookie_decode(const char *in, char *out, size_t out_len) {
    if (!in || !out || out_len == 0) return -1;
    size_t len = strlen(in);
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        if (j >= out_len - 1) return -1;
        if (in[i] == '%' && i + 2 < len) {
            int hi = cookie_hex_val[(unsigned char)in[i + 1]];
            int lo = cookie_hex_val[(unsigned char)in[i + 2]];
            if (hi >= 0 && lo >= 0) {
                unsigned int hex = (unsigned int)((hi << 4) | lo);
                if (hex == 0) {
                    return -1;
                }
                out[j++] = (char)hex;
                i += 2;
                continue;
            }
        }
        out[j++] = in[i];
    }
    out[j] = '\0';
    return (int)j;
}

void cwist_cookie_parse(cwist_query_map *map, const char *header) {
    if (!map || !header || !*header) return;

    char *buf = cwist_strdup(header);
    if (!buf) return;

    char *save = NULL;
    char *pair = strtok_r(buf, ";", &save);
    while (pair) {
        /* trim leading whitespace */
        while (*pair == ' ' || *pair == '\t') pair++;
        char *eq = strchr(pair, '=');
        if (eq) {
            *eq = '\0';
            char *name = pair;
            char *value = eq + 1;
            /* trim trailing whitespace on name */
            size_t nlen = strlen(name);
            while (nlen > 0 && (name[nlen - 1] == ' ' || name[nlen - 1] == '\t')) {
                name[--nlen] = '\0';
            }

            /* RFC 6265 section 5.2: trim the value as well (#1675). */
            while (*value == ' ' || *value == '\t') value++;
            size_t vlen = strlen(value);
            while (vlen > 0 && (value[vlen - 1] == ' ' || value[vlen - 1] == '\t')) {
                value[--vlen] = '\0';
            }
            if (vlen >= 2 && value[0] == '"' && value[vlen - 1] == '"') {
                value++;
                vlen -= 2;
                value[vlen] = '\0';
            }
            if (nlen > 0 && cwist_query_map_get(map, name) == NULL) {
                if (cwist_cookie_decode(value, value, vlen + 1) >= 0) {
                    cwist_query_map_set(map, name, value);
                }
            }
        }
        pair = strtok_r(NULL, ";", &save);
    }
    cwist_free(buf);
}

const char *cwist_cookie_get(cwist_query_map *map, const char *name) {
    if (!map || !name) return NULL;
    return cwist_query_map_get(map, name);
}

static int cookie_append(cwist_sstring *cookie, const char *text) {
    cwist_error_t err = cwist_sstring_append(cookie, text);
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    return ok ? 0 : -1;
}

static int cookie_append_attr(cwist_sstring *cookie, const char *prefix, const char *value) {
    return cookie_append(cookie, prefix) == 0 ? cookie_append(cookie, value) : -1;
}

static bool cookie_name_is_valid(const char *name) {
    if (!name || !*name) return false;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        unsigned char c = *p;
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            c == '!' || c == '#' || c == '$' || c == '%' || c == '&' || c == '\'' || c == '*' ||
            c == '+' || c == '-' || c == '.' || c == '^' || c == '_' || c == '`' || c == '|' ||
            c == '~')
            continue;
        return false;
    }
    return true;
}

static bool cookie_path_is_valid(const char *path) {
    if (!path || !*path) return false;
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        if (*p < 0x20 || *p == 0x7f || *p == ';') return false;
    }
    return true;
}

static bool cookie_domain_is_valid(const char *domain) {
    if (!domain || !*domain) return false;
    for (const unsigned char *p = (const unsigned char *)domain; *p; p++) {
        if ((*p >= '0' && *p <= '9') || (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
            *p == '-' || *p == '.')
            continue;
        return false;
    }
    return true;
}

static bool cookie_same_site_is_valid(const char *same_site) {
    return same_site && (strcmp(same_site, "Strict") == 0 || strcmp(same_site, "Lax") == 0 ||
                         strcmp(same_site, "None") == 0);
}

static bool cookie_options_are_valid(const char *name, const cwist_cookie_options *opts) {
    /* Without options the cookie carries no Secure attribute, which the
     * __Secure- and __Host- prefixes require (RFC 6265bis section 4.1.3). */
    if (!opts) return strncasecmp(name, "__Secure-", 9) != 0 && strncasecmp(name, "__Host-", 7) != 0;
    if (opts->path && !cookie_path_is_valid(opts->path)) return false;
    if (opts->domain && !cookie_domain_is_valid(opts->domain)) return false;
    if (opts->same_site && !cookie_same_site_is_valid(opts->same_site)) return false;
    if (opts->same_site && strcmp(opts->same_site, "None") == 0 && !opts->secure) return false;
    if (strncasecmp(name, "__Secure-", 9) == 0 && !opts->secure) return false;
    if (strncasecmp(name, "__Host-", 7) == 0 &&
        (!opts->secure || opts->domain || !opts->path || strcmp(opts->path, "/") != 0))
        return false;
    return true;
}

static bool cookie_expires_is_valid(const char *expires) {
    if (!expires || !*expires) return false;
    bool has_non_space = false;
    for (const unsigned char *p = (const unsigned char *)expires; *p; p++) {
        unsigned char c = *p;
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            c == ',' || c == ':' || c == '-') {
            has_non_space = true;
            continue;
        }
        if (c == ' ') continue;
        return false;
    }
    return has_non_space;
}

static cwist_error_t cookie_result(int16_t code) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = code;
    return err;
}

static int cookie_set_internal(cwist_http_response *res, const char *name, const char *value,
                               const cwist_cookie_options *opts, const char *expires_http_date,
                               bool partitioned) {
    if (!res || !cookie_name_is_valid(name) || !cookie_options_are_valid(name, opts)) return -1;
    if (partitioned && (!opts || !opts->secure)) return -1;
    if (expires_http_date && !cookie_expires_is_valid(expires_http_date)) return -1;

    char *encoded = value ? cwist_cookie_encode(value) : cwist_strdup("");
    if (!encoded) return -1;

    cwist_sstring *cookie = cwist_sstring_create();
    if (!cookie) {
        cwist_free(encoded);
        return -1;
    }

    bool ok = cookie_append(cookie, name) == 0 && cookie_append(cookie, "=") == 0 &&
              cookie_append(cookie, encoded) == 0;
    cwist_free(encoded);

    if (ok && opts) {
        if (opts->path) ok = cookie_append_attr(cookie, "; Path=", opts->path) == 0;
        if (ok && opts->domain) ok = cookie_append_attr(cookie, "; Domain=", opts->domain) == 0;
        if (ok && opts->max_age_seconds > 0) {
            char buf[64];
            snprintf(buf, sizeof(buf), "; Max-Age=%d", opts->max_age_seconds);
            ok = cookie_append(cookie, buf) == 0;
        }
    }
    if (ok && expires_http_date) {
        ok = cookie_append_attr(cookie, "; Expires=", expires_http_date) == 0;
    }
    if (ok && opts) {
        if (ok && opts->http_only) ok = cookie_append(cookie, "; HttpOnly") == 0;
        if (ok && opts->secure) ok = cookie_append(cookie, "; Secure") == 0;
        if (ok && opts->same_site)
            ok = cookie_append_attr(cookie, "; SameSite=", opts->same_site) == 0;
    }
    if (ok && partitioned) {
        ok = cookie_append(cookie, "; Partitioned") == 0;
    }

    int rc = ok ? add_set_cookie(res, cookie->data) : -1;
    cwist_sstring_destroy(cookie);
    return rc;
}

int cwist_cookie_set(cwist_http_response *res, const char *name, const char *value,
                     const cwist_cookie_options *opts) {
    return cookie_set_internal(res, name, value, opts, NULL, false);
}

cwist_error_t cwist_cookie_set_ex(cwist_http_response *res, const char *name, const char *value,
                                  const cwist_cookie_options *opts, const char *expires_http_date,
                                  bool partitioned) {
    int rc = cookie_set_internal(res, name, value, opts, expires_http_date, partitioned);
    return cookie_result(rc == 0 ? 0 : -1);
}

int cwist_cookie_delete_ex(cwist_http_response *res, const char *name,
                           const cwist_cookie_options *opts) {
    if (!res || !cookie_name_is_valid(name) || !cookie_options_are_valid(name, opts)) return -1;

    cwist_sstring *cookie = cwist_sstring_create();
    if (!cookie) return -1;

    bool ok = cookie_append(cookie, name) == 0 && cookie_append(cookie, "=; Max-Age=0") == 0;
    if (ok && opts) {
        if (opts->path) ok = cookie_append_attr(cookie, "; Path=", opts->path) == 0;
        if (ok && opts->domain) ok = cookie_append_attr(cookie, "; Domain=", opts->domain) == 0;
        if (ok && opts->http_only) ok = cookie_append(cookie, "; HttpOnly") == 0;
        if (ok && opts->secure) ok = cookie_append(cookie, "; Secure") == 0;
        if (ok && opts->same_site)
            ok = cookie_append_attr(cookie, "; SameSite=", opts->same_site) == 0;
    }
    int rc = ok ? add_set_cookie(res, cookie->data) : -1;
    cwist_sstring_destroy(cookie);
    return rc;
}

int cwist_cookie_delete(cwist_http_response *res, const char *name) {
    cwist_cookie_options opts = {.path = "/"};
    return cwist_cookie_delete_ex(res, name, &opts);
}
