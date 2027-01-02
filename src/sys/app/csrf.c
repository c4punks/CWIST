/** @file csrf.c @brief Signed double-submit CSRF protection. */
#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/csrf.h>
#include <cwist/net/http/cookie.h>
#include <cwist/net/http/multipart.h>
#include <cwist/core/mem/alloc.h>
#include "../../net/http/session_internal.h"
#include <openssl/hmac.h>
#include <openssl/mem.h>
#include <pthread.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define CWIST_CSRF_COOKIE_NAME "csrf_token"
#define CWIST_CSRF_TOKEN_BYTES 32
#define CWIST_CSRF_TOKEN_CHARS (CWIST_CSRF_TOKEN_BYTES * 2)

/**
 * @brief Check whether an HTTP method is exempt from CSRF validation.
 * @param method HTTP method to test.
 * @return true for GET, HEAD, and OPTIONS; false otherwise.
 */
static bool csrf_safe_method(cwist_http_method_t method) {
    return method == CWIST_HTTP_GET || method == CWIST_HTTP_HEAD || method == CWIST_HTTP_OPTIONS;
}

/**
 * @brief Generate a new random CSRF token.
 * Reads 32 bytes from /dev/urandom and hex-encodes them into a
 * 64-character NUL-terminated string.
 * @return Newly allocated token string on success; NULL on I/O failure or
 *         allocation failure. Caller owns the returned buffer and must free
 *         it with cwist_free().
 */
static char *csrf_generate_token(void) {
    unsigned char bytes[CWIST_CSRF_TOKEN_BYTES];
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    size_t got = 0;
    while (got < sizeof(bytes)) {
        ssize_t n = read(fd, bytes + got, sizeof(bytes) - got);
        if (n > 0) {
            got += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        close(fd);
        return NULL;
    }
    close(fd);
    static const char hex[] = "0123456789abcdef";
    char *token = cwist_alloc(CWIST_CSRF_TOKEN_CHARS + 1);
    if (!token) return NULL;
    for (size_t i = 0; i < sizeof(bytes); ++i) {
        token[2 * i] = hex[bytes[i] >> 4];
        token[2 * i + 1] = hex[bytes[i] & 15U];
    }
    token[CWIST_CSRF_TOKEN_CHARS] = '\0';
    return token;
}

static pthread_once_t csrf_fallback_once = PTHREAD_ONCE_INIT;
static char csrf_fallback_secret[CWIST_CSRF_TOKEN_CHARS + 1];

static void csrf_fallback_init(void) {
    char *secret = csrf_generate_token();
    if (secret) {
        memcpy(csrf_fallback_secret, secret, CWIST_CSRF_TOKEN_CHARS + 1);
        cwist_free(secret);
    }
}

static const char *csrf_secret(const cwist_http_request *req, char **owned_secret) {
    *owned_secret = NULL;
    if (req && req->app) {
        char *dup = cwist_session_internal_dup_secret(req->app);
        if (dup) {
            *owned_secret = dup;
            return dup;
        }
    }
    pthread_once(&csrf_fallback_once, csrf_fallback_init);
    return csrf_fallback_secret[0] ? csrf_fallback_secret : NULL;
}

static void csrf_parse_all_cookies(const cwist_http_request *req, cwist_query_map *cookies) {
    if (!req || !cookies) return;
    for (const cwist_http_header_node *node = req->headers; node; node = node->next) {
        if (node->key && node->key->data && node->value && node->value->data &&
            strcasecmp(node->key->data, "Cookie") == 0) {
            cwist_cookie_parse(cookies, node->value->data);
        }
    }
}

static const char *csrf_session_cookie_value(const cwist_http_request *req,
                                             cwist_query_map *cookies) {
    if (!cookies) return NULL;
    char *name_copy = (req && req->app) ? cwist_session_internal_dup_name(req->app) : NULL;
    const char *session_name = name_copy ? name_copy : "cwist_session";
    const char *val = NULL;
    bool selected_host = false;
    if (req && req->app && req->app->use_ssl && strncasecmp(session_name, "__Host-", 7) != 0) {
        size_t s_len = strlen(session_name);
        if (s_len > SIZE_MAX - 8) {
            cwist_free(name_copy);
            return NULL;
        }
        char *host_name = (char *)cwist_alloc(7 + s_len + 1);
        if (!host_name) {
            cwist_free(name_copy);
            return NULL;
        }
        memcpy(host_name, "__Host-", 7);
        memcpy(host_name + 7, session_name, s_len + 1);
        val = cwist_cookie_get(cookies, host_name);
        if (val) selected_host = true;
        cwist_free(host_name);
    }
    if (!selected_host) {
        val = cwist_cookie_get(cookies, session_name);
    }
    cwist_free(name_copy);
    /* When session middleware ran before CSRF using the same preferred cookie,
     * bind to the stable session ID (__cwist_jti) so flash/session mutations
     * do not rotate the CSRF token. */
    if (val && val[0] && req && req->session) {
        const char *sid = cwist_session_internal_id(req->session);
        if (sid) return sid;
    }
    return val;
}

static bool csrf_sign(const cwist_http_request *req, const char *nonce, const char *session_binding,
                      char signature[65]) {
    char *owned_secret = NULL;
    const char *secret = csrf_secret(req, &owned_secret);
    if (!secret) return false;

    size_t secret_len = strlen(secret);
    if (secret_len > (size_t)INT_MAX) {
        if (owned_secret) {
            OPENSSL_cleanse(owned_secret, secret_len);
            cwist_free(owned_secret);
        }
        return false;
    }

    static const unsigned char domain[] = "cwist-csrf-v1";
    unsigned char key[32];
    unsigned int key_len = 0;
    unsigned char *mac =
        HMAC(EVP_sha256(), secret, (int)secret_len, domain, sizeof(domain) - 1, key, &key_len);
    if (owned_secret) {
        OPENSSL_cleanse(owned_secret, secret_len);
        cwist_free(owned_secret);
    }
    if (!mac || key_len != sizeof(key)) {
        OPENSSL_cleanse(key, sizeof(key));
        return false;
    }

    HMAC_CTX *ctx = HMAC_CTX_new();
    if (!ctx) {
        OPENSSL_cleanse(key, sizeof(key));
        return false;
    }
    size_t bind_len = session_binding ? strlen(session_binding) : 0;
    unsigned char len_buf[8];
    for (size_t i = 0; i < 8; i++) len_buf[i] = (unsigned char)((uint64_t)bind_len >> (8 * i));

    unsigned char digest[32];
    unsigned int digest_len = 0;
    int ok = HMAC_Init_ex(ctx, key, (int)sizeof(key), EVP_sha256(), NULL) == 1 &&
             HMAC_Update(ctx, (const unsigned char *)nonce, CWIST_CSRF_TOKEN_CHARS) == 1 &&
             HMAC_Update(ctx, len_buf, sizeof(len_buf)) == 1 &&
             (bind_len == 0 ||
              HMAC_Update(ctx, (const unsigned char *)session_binding, bind_len) == 1) &&
             HMAC_Final(ctx, digest, &digest_len) == 1 && digest_len == sizeof(digest);
    HMAC_CTX_free(ctx);
    OPENSSL_cleanse(key, sizeof(key));
    if (!ok) return false;

    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(digest); i++) {
        signature[2 * i] = hex[digest[i] >> 4];
        signature[2 * i + 1] = hex[digest[i] & 15U];
    }
    signature[64] = '\0';
    return true;
}

static size_t csrf_strip_default_port(const char *s, const char *default_port) {
    size_t len = strlen(s);
    size_t plen = strlen(default_port);
    if (len > plen && memcmp(s + len - plen, default_port, plen) == 0) {
        size_t base_len = len - plen;
        if (s[0] == '[') {
            if (s[base_len - 1] == ']') return base_len;
        } else if (!memchr(s, ':', base_len)) {
            return base_len;
        }
    }
    return len;
}

static bool csrf_origin_allowed(const cwist_http_request *req) {
    const char *sfs = cwist_http_header_get(req->headers, "Sec-Fetch-Site");
    if (sfs && strcasecmp(sfs, "cross-site") == 0) return false;

    const char *origin = cwist_http_header_get(req->headers, "Origin");
    if (!origin) return true;
    if (strcasecmp(origin, "null") == 0) return false;

    const char *authority = NULL;
    const char *default_port = NULL;
    if (strncasecmp(origin, "https://", 8) == 0) {
        authority = origin + 8;
        default_port = ":443";
    } else if (strncasecmp(origin, "http://", 7) == 0) {
        if (req->app && req->app->use_ssl) return false;
        authority = origin + 7;
        default_port = ":80";
    } else {
        return false;
    }

    if (!authority[0]) return false;
    for (const char *p = authority; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c <= ' ' || c == '/' || c == '\\' || c == '?' || c == '#' || c == '@') {
            return false;
        }
    }

    const char *host = cwist_http_header_get(req->headers, "Host");
    if (!host || !host[0]) return false;
    size_t auth_len = csrf_strip_default_port(authority, default_port);
    size_t host_len = csrf_strip_default_port(host, default_port);
    return auth_len > 0 && auth_len == host_len && strncasecmp(authority, host, auth_len) == 0;
}

/**
 * @brief Compare two strings for equality in constant time.
 * @param a First string; may be NULL.
 * @param b Second string; may be NULL.
 * @return true if both strings are non-NULL, equal in length and content;
 *         false otherwise.
 */
static bool csrf_equal(const char *a, const char *b) {
    if (!a || !b) return false;
    size_t alen = strlen(a), blen = strlen(b);
    size_t diff = alen ^ blen;
    size_t limit = alen > blen ? alen : blen;
    for (size_t i = 0; i < limit; ++i) {
        unsigned char ac = i < alen ? (unsigned char)a[i] : 0;
        unsigned char bc = i < blen ? (unsigned char)b[i] : 0;
        diff |= (size_t)(ac ^ bc);
    }
    return diff == 0;
}

static bool csrf_token_valid(const cwist_http_request *req, const char *token,
                             const char *session_binding) {
    if (!token || strlen(token) != CWIST_CSRF_TOKEN_CHARS * 2 + 1 ||
        token[CWIST_CSRF_TOKEN_CHARS] != '.')
        return false;
    char signature[65];
    return csrf_sign(req, token, session_binding, signature) &&
           csrf_equal(token + CWIST_CSRF_TOKEN_CHARS + 1, signature);
}

/**
 * @brief Decode a single hexadecimal digit character to its numeric value.
 * @param c Character to decode.
 * @return Numeric value 0-15 on success; -1 if @p c is not a hex digit.
 */
static int hex_value(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static char *csrf_multipart_value(const cwist_http_request *req) {
    const char *content_type = cwist_http_header_get(req->headers, "Content-Type");
    char *boundary = cwist_multipart_extract_boundary(content_type);
    if (!boundary) return NULL;
    cwist_multipart_result *parts =
        cwist_multipart_parse(req->body->data, req->body->size, boundary);
    cwist_free(boundary);
    if (!parts) return NULL;
    char *value = NULL;
    for (cwist_multipart_field *field = parts->fields; field; field = field->next) {
        if (!field->name ||
            (strcmp(field->name, "_csrf") != 0 && strcmp(field->name, "csrf_token") != 0))
            continue;
        value = cwist_alloc(field->data_len + 1);
        if (value) {
            if (field->data_len) memcpy(value, field->data, field->data_len);
            value[field->data_len] = '\0';
        }
        break;
    }
    cwist_multipart_result_destroy(parts);
    return value;
}

/**
 * @brief Extract and URL-decode the CSRF token from a form-encoded body.
 * Scans the request body for a "_csrf" or "csrf_token" field and decodes
 * its value ('+' becomes a space, '%XX' becomes the byte). Stops at the
 * first matching field.
 * @param req Request whose body is parsed.
 * @return Newly allocated decoded value on success; NULL if no matching
 *         field exists, on malformed percent-encoding, or on allocation
 *         failure. Caller owns the returned buffer and must free it with
 *         cwist_free().
 */
static char *csrf_form_value(const cwist_http_request *req) {
    if (!req || !req->body || !req->body->data) return NULL;
    const char *content_type = cwist_http_header_get(req->headers, "Content-Type");
    if (content_type && strncasecmp(content_type, "multipart/form-data", 19) == 0)
        return csrf_multipart_value(req);
    if (content_type && strncasecmp(content_type, "application/x-www-form-urlencoded", 33) != 0)
        return NULL;
    const char *body = req->body->data;
    size_t len = req->body->size;
    size_t pos = 0;
    while (pos < len) {
        size_t field_start = pos;
        while (pos < len && body[pos] != '&') ++pos;
        size_t field_end = pos++;
        const char *eq = memchr(body + field_start, '=', field_end - field_start);
        size_t key_len = eq ? (size_t)(eq - (body + field_start)) : field_end - field_start;
        if (!((key_len == 5 && memcmp(body + field_start, "_csrf", 5) == 0) ||
              (key_len == 10 && memcmp(body + field_start, "csrf_token", 10) == 0)))
            continue;
        const char *value = eq ? eq + 1 : "";
        size_t value_len = eq ? field_end - (size_t)(value - body) : 0;
        char *decoded = cwist_alloc(value_len + 1);
        if (!decoded) return NULL;
        size_t out = 0;
        for (size_t i = 0; i < value_len; ++i) {
            unsigned char c = (unsigned char)value[i];
            if (c == '+') {
                decoded[out++] = ' ';
            } else if (c == '%') {
                if (i + 2 >= value_len) {
                    cwist_free(decoded);
                    return NULL;
                }
                int hi = hex_value((unsigned char)value[i + 1]);
                int lo = hex_value((unsigned char)value[i + 2]);
                if (hi < 0 || lo < 0 || (hi == 0 && lo == 0)) {
                    cwist_free(decoded);
                    return NULL;
                }
                decoded[out++] = (char)((hi << 4) | lo);
                i += 2;
            } else {
                decoded[out++] = (char)c;
            }
        }
        decoded[out] = '\0';
        return decoded;
    }
    return NULL;
}

/**
 * @brief Set the CSRF cookie on the response.
 * Cookie is scoped to path "/", expires after 30 days, is always Secure,
 * and uses SameSite=Strict. Not HttpOnly so client-side code can read it
 * for form submission. HTTPS uses the __Host- prefix.
 * @param req Current request (used to determine SSL usage).
 * @param res Response to attach the cookie to.
 * @param token Token value to store in the cookie.
 */
static int csrf_issue_cookie(cwist_http_request *req, cwist_http_response *res, const char *token) {
    cwist_cookie_options options = {0};
    options.path = "/";
    options.max_age_seconds = 30 * 24 * 60 * 60;
    options.http_only = false;
    options.secure = true;
    options.same_site = "Strict";
    const char *name =
        req && req->app && req->app->use_ssl ? "__Host-csrf" : CWIST_CSRF_COOKIE_NAME;
    return cwist_cookie_set(res, name, token, &options);
}

/**
 * @brief CSRF protection middleware handler.
 * Ensures every request carries a CSRF token cookie, refreshing it when
 * absent. For unsafe methods (not GET/HEAD/OPTIONS) it validates the token
 * from the X-CSRF-Token header or the parsed form body against the cookie
 * and rejects mismatches with 403 Forbidden. Stores the current token in
 * req->csrf_token (freeing any previous value). Safe methods are passed
 * through to @p next.
 * @param req Current request; receives the token in req->csrf_token.
 * @param res Response object; status and cookie may be modified.
 * @param next Handler to invoke when the request passes validation.
 */
static void csrf_handler(cwist_http_request *req, cwist_http_response *res,
                         cwist_handler_func next) {
    if (!req || !res) return;
    if (!csrf_safe_method(req->method) && !csrf_origin_allowed(req)) {
        res->status_code = CWIST_HTTP_FORBIDDEN;
        cwist_sstring_assign(res->body, "CSRF origin check failed");
        return;
    }
    /* Keep __Host-csrf when TLS is terminated by CWIST. When use_ssl is false,
     * keep csrf_token for HTTP/test compatibility (browsers reject __Host-
     * cookies over plain HTTP). */
    const char *cookie_name =
        req && req->app && req->app->use_ssl ? "__Host-csrf" : CWIST_CSRF_COOKIE_NAME;
    cwist_query_map *cookies = cwist_query_map_create();
    const char *cookie = NULL;
    const char *session_binding = NULL;
    if (cookies) {
        csrf_parse_all_cookies(req, cookies);
        cookie = cwist_cookie_get(cookies, cookie_name);
        session_binding = csrf_session_cookie_value(req, cookies);
    }
    if (req->csrf_token) {
        cwist_free(req->csrf_token);
        req->csrf_token = NULL;
    }
    if (!cookie || !csrf_token_valid(req, cookie, session_binding)) {
        char *nonce = csrf_generate_token();
        char signature[65];
        if (!nonce || !csrf_sign(req, nonce, session_binding, signature)) {
            cwist_free(nonce);
            if (cookies) cwist_query_map_destroy(cookies);
            res->status_code = CWIST_HTTP_INTERNAL_ERROR;
            return;
        }
        char token[CWIST_CSRF_TOKEN_CHARS * 2 + 2];
        snprintf(token, sizeof(token), "%s.%s", nonce, signature);
        cwist_free(nonce);
        req->csrf_token = cwist_strdup(token);
        csrf_issue_cookie(req, res, token);
        if (cookies) cwist_query_map_destroy(cookies);
        if (csrf_safe_method(req->method))
            next(req, res);
        else {
            res->status_code = CWIST_HTTP_FORBIDDEN;
            cwist_sstring_assign(res->body, "CSRF token missing");
        }
        return;
    }
    req->csrf_token = cwist_strdup(cookie);
    if (csrf_safe_method(req->method)) {
        cwist_query_map_destroy(cookies);
        next(req, res);
        return;
    }
    const char *header = cwist_http_header_get(req->headers, "X-CSRF-Token");
    char *form = header ? NULL : csrf_form_value(req);
    bool valid = csrf_equal(header ? header : form, cookie);
    if (form) cwist_free(form);
    cwist_query_map_destroy(cookies);
    if (!valid) {
        res->status_code = CWIST_HTTP_FORBIDDEN;
        cwist_sstring_assign(res->body, "CSRF token invalid");
        return;
    }
    next(req, res);
}

/**
 * @brief Create the CSRF protection middleware.
 * @param app Application instance; the request uses its session secret and TLS mode.
 * @return The CSRF middleware handler function.
 */
cwist_middleware_func cwist_mw_csrf(cwist_app *app) {
    (void)app;
    /* Create the fallback signing key now, during setup and before worker
     * processes fork, so every worker signs and checks tokens with the same
     * key. Created lazily, each worker had its own key and rejected the
     * others' tokens (#987). */
    pthread_once(&csrf_fallback_once, csrf_fallback_init);
    return csrf_handler;
}
/**
 * @brief Get the CSRF token associated with a request.
 * @param req Request to query.
 * @return The request's CSRF token, or NULL if @p req is NULL or no token
 *         has been set. The returned pointer is owned by the request.
 */
const char *cwist_csrf_token(cwist_http_request *req) {
    return req ? req->csrf_token : NULL;
}

cwist_error_t cwist_csrf_rotate_token(cwist_http_request *req, cwist_http_response *res) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!req || !res) {
        err.error.err_i16 = -EINVAL;
        return err;
    }

    pthread_once(&csrf_fallback_once, csrf_fallback_init);

    cwist_query_map *cookies = cwist_query_map_create();
    if (!cookies) {
        err.error.err_i16 = -ENOMEM;
        return err;
    }
    csrf_parse_all_cookies(req, cookies);
    const char *session_binding = NULL;
    bool authoritative = false;
    if (req->session) {
        if (cwist_session_internal_csrf_binding(req->session, &session_binding, &authoritative) !=
            0) {
            cwist_query_map_destroy(cookies);
            err.error.err_i16 = -ENOMEM;
            return err;
        }
    }
    if (!authoritative) {
        session_binding = csrf_session_cookie_value(req, cookies);
    }

    char *nonce = csrf_generate_token();
    char signature[65];
    if (!nonce || !csrf_sign(req, nonce, session_binding, signature)) {
        cwist_free(nonce);
        cwist_query_map_destroy(cookies);
        err.error.err_i16 = -EIO;
        return err;
    }

    char token[CWIST_CSRF_TOKEN_CHARS * 2 + 2];
    snprintf(token, sizeof(token), "%s.%s", nonce, signature);
    cwist_free(nonce);
    cwist_query_map_destroy(cookies);

    char *dup = cwist_strdup(token);
    if (!dup) {
        err.error.err_i16 = -ENOMEM;
        return err;
    }
    if (csrf_issue_cookie(req, res, dup) != 0) {
        cwist_free(dup);
        err.error.err_i16 = -ENOMEM;
        return err;
    }

    if (req->csrf_token) cwist_free(req->csrf_token);
    req->csrf_token = dup;
    err.error.err_i16 = 0;
    return err;
}
