#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "tls_chain.h"
#include "curl_global.h"
#include <cwist/core/mem/alloc.h>

#include <curl/curl.h>

#include <limits.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifdef CWIST_TLS_MBEDTLS
/* mbedTLS backend (CWIST_TLS=mbedtls): the AIA chain-autoload machinery
 * below is built on BoringSSL's X509/ASN.1/PKCS#7 API, which has no mbedTLS
 * counterpart in the seam.  Chain autoload degrades to a no-op: the PEM
 * served by cwist_https_init_context() must already carry any intermediates
 * (mbedtls_x509_crt_parse_file() loads the whole file). */

int cwist_tls_autoload_intermediates(SSL_CTX *ssl_ctx) {
    (void)ssl_ctx;
    return 0;
}
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <stdio.h>
#include <sys/socket.h>
#include <time.h>
#include <openssl/asn1.h>
#include <openssl/bio.h>
#include <openssl/bytestring.h>
#include <openssl/err.h>
#include <openssl/nid.h>
#include <openssl/obj.h>
#include <openssl/pem.h>
#include <openssl/pkcs7.h>
#include <openssl/x509.h>

#define CWIST_AIA_MAX_RESPONSE_BYTES (1024u * 1024u)
#define CWIST_AIA_MAX_CHAIN_DEPTH 8
#define CWIST_AIA_MAX_REDIRECTS 3
#define CWIST_AIA_MAX_URLS_PER_CERT 4
#define CWIST_AIA_CONNECT_TIMEOUT_MS 2000L
#define CWIST_AIA_TIMEOUT_MS 5000L
#define CWIST_AIA_TOTAL_BUDGET_MS 10000ULL

typedef struct cwist_cert_fetch_buffer {
    uint8_t *data;
    size_t len;
    size_t cap;
} cwist_cert_fetch_buffer;

/**
 * @brief Check whether a URL uses the http or https scheme.
 *
 * Comparison is case-insensitive and matches only the scheme prefix.
 *
 * @param url URL string to inspect; may be NULL.
 * @return true if @p url starts with "http://" or "https://", false otherwise.
 */
static bool cwist_url_has_http_scheme(const char *url) {
    return url && (strncasecmp(url, "http://", 7) == 0 || strncasecmp(url, "https://", 8) == 0);
}

static bool cwist_url_has_https_scheme(const char *url) {
    return url && strncasecmp(url, "https://", 8) == 0;
}

static uint64_t cwist_aia_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static uint64_t cwist_aia_deadline_ms(uint64_t budget_ms) {
    uint64_t now_ms = cwist_aia_now_ms();
    if (now_ms == 0) return 0;
    if (UINT64_MAX - now_ms < budget_ms) return UINT64_MAX;
    return now_ms + budget_ms;
}

static long cwist_aia_remaining_ms(uint64_t deadline_ms) {
    if (deadline_ms == 0) return CWIST_AIA_TIMEOUT_MS;
    uint64_t now_ms = cwist_aia_now_ms();
    if (now_ms >= deadline_ms) return 0;
    uint64_t rem = deadline_ms - now_ms;
    return (rem > (uint64_t)LONG_MAX) ? LONG_MAX : (long)rem;
}

static bool cwist_ipv4_is_blocked(uint32_t addr_host_order) {
    if ((addr_host_order & 0xFF000000u) == 0x00000000u) return true; /* 0.0.0.0/8 */
    if ((addr_host_order & 0xFF000000u) == 0x0A000000u) return true; /* 10.0.0.0/8 */
    if ((addr_host_order & 0xFFC00000u) == 0x64400000u) return true; /* 100.64.0.0/10 */
    if ((addr_host_order & 0xFF000000u) == 0x7F000000u) return true; /* 127.0.0.0/8 */
    if ((addr_host_order & 0xFFFF0000u) == 0xA9FE0000u) return true; /* 169.254.0.0/16 */
    if ((addr_host_order & 0xFFF00000u) == 0xAC100000u) return true; /* 172.16.0.0/12 */
    if ((addr_host_order & 0xFFFFFF00u) == 0xC0000000u) return true; /* 192.0.0.0/24 */
    if ((addr_host_order & 0xFFFFFF00u) == 0xC0000200u) return true; /* 192.0.2.0/24 TEST-NET-1 */
    if ((addr_host_order & 0xFFFF0000u) == 0xC0A80000u) return true; /* 192.168.0.0/16 */
    if ((addr_host_order & 0xFFFE0000u) == 0xC6120000u) return true; /* 198.18.0.0/15 */
    if ((addr_host_order & 0xFFFFFF00u) == 0xC6336400u) return true; /* 198.51.100.0/24 TEST-NET-2 */
    if ((addr_host_order & 0xFFFFFF00u) == 0xCB007100u) return true; /* 203.0.113.0/24 TEST-NET-3 */
    if ((addr_host_order & 0xF0000000u) == 0xE0000000u) return true; /* 224.0.0.0/4 multicast */
    if ((addr_host_order & 0xF0000000u) == 0xF0000000u) return true; /* 240.0.0.0/4 reserved */
    return false;
}

static bool cwist_cert_ip_is_blocked(const struct sockaddr *sa) {
    if (!sa) return true;
    if (sa->sa_family == AF_INET) {
        const struct sockaddr_in *sin = (const struct sockaddr_in *)sa;
        return cwist_ipv4_is_blocked(ntohl(sin->sin_addr.s_addr));
    }
    if (sa->sa_family == AF_INET6) {
        const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)sa;
        const uint8_t *b = sin6->sin6_addr.s6_addr;

        bool all_zero = true;
        for (int i = 0; i < 16; i++) {
            if (b[i] != 0) {
                all_zero = false;
                break;
            }
        }
        if (all_zero) return true; /* :: unspecified */

        bool is_loopback = true;
        for (int i = 0; i < 15; i++) {
            if (b[i] != 0) {
                is_loopback = false;
                break;
            }
        }
        if (is_loopback && b[15] == 1) return true; /* ::1 loopback */

        /* IPv4-mapped ::ffff:0:0/96 */
        bool v4_mapped = true;
        for (int i = 0; i < 10; i++) {
            if (b[i] != 0) {
                v4_mapped = false;
                break;
            }
        }
        if (v4_mapped && b[10] == 0xFF && b[11] == 0xFF) {
            uint32_t v4 = ((uint32_t)b[12] << 24) | ((uint32_t)b[13] << 16) |
                          ((uint32_t)b[14] << 8) | (uint32_t)b[15];
            return cwist_ipv4_is_blocked(v4);
        }

        /* IPv4-translated ::ffff:0:0:0/96 (RFC 2765) */
        bool v4_translated = true;
        for (int i = 0; i < 8; i++) {
            if (b[i] != 0) {
                v4_translated = false;
                break;
            }
        }
        if (v4_translated && b[8] == 0xFF && b[9] == 0xFF && b[10] == 0x00 && b[11] == 0x00) {
            uint32_t v4 = ((uint32_t)b[12] << 24) | ((uint32_t)b[13] << 16) |
                          ((uint32_t)b[14] << 8) | (uint32_t)b[15];
            return cwist_ipv4_is_blocked(v4);
        }

        /* NAT64 well-known prefix 64:ff9b::/96 */
        if (b[0] == 0x00 && b[1] == 0x64 && b[2] == 0xFF && b[3] == 0x9B &&
            b[4] == 0 && b[5] == 0 && b[6] == 0 && b[7] == 0 &&
            b[8] == 0 && b[9] == 0 && b[10] == 0 && b[11] == 0) {
            uint32_t v4 = ((uint32_t)b[12] << 24) | ((uint32_t)b[13] << 16) |
                          ((uint32_t)b[14] << 8) | (uint32_t)b[15];
            return cwist_ipv4_is_blocked(v4);
        }

        /* Local-use NAT64 prefix 64:ff9b:1::/48 (RFC 8215) */
        if (b[0] == 0x00 && b[1] == 0x64 && b[2] == 0xFF && b[3] == 0x9B &&
            b[4] == 0x00 && b[5] == 0x01) {
            return true;
        }

        /* 6to4 prefix 2002::/16 (RFC 3056) */
        if (b[0] == 0x20 && b[1] == 0x02) return true;

        /* Teredo prefix 2001::/32 (RFC 4380) */
        if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x00 && b[3] == 0x00) return true;

        /* Documentation prefix 2001:db8::/32 (RFC 3849) */
        if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x0D && b[3] == 0xB8) return true;

        /* Benchmarking prefix 2001:2::/48 (RFC 5180) */
        if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x00 && b[3] == 0x02 &&
            b[4] == 0x00 && b[5] == 0x00) {
            return true;
        }

        /* Deprecated IPv4-compatible ::a.b.c.d */
        if (v4_mapped && b[10] == 0 && b[11] == 0) {
            return true;
        }

        if ((b[0] & 0xFE) == 0xFC) return true; /* fc00::/7 unique local */
        if (b[0] == 0xFE && (b[1] & 0xC0) == 0x80) return true; /* fe80::/10 link-local */
        if (b[0] == 0xFE && (b[1] & 0xC0) == 0xC0) return true; /* fec0::/10 site-local */
        if (b[0] == 0xFF) return true; /* ff00::/8 multicast */
        if (b[0] == 0x01 && b[1] == 0x00 && b[2] == 0 && b[3] == 0 &&
            b[4] == 0 && b[5] == 0 && b[6] == 0 && b[7] == 0) {
            return true; /* 100::/64 discard */
        }
        return false;
    }
    return true;
}

static bool cwist_cert_url_parse_host_port(const char *url, char *host_out, size_t host_cap,
                                           int *port_out) {
    if (!url || !host_out || host_cap == 0 || !port_out) return false;
    const char *p = NULL;
    int default_port = 80;
    if (strncasecmp(url, "https://", 8) == 0) {
        p = url + 8;
        default_port = 443;
    } else if (strncasecmp(url, "http://", 7) == 0) {
        p = url + 7;
        default_port = 80;
    } else {
        return false;
    }

    const char *auth_end = p;
    while (*auth_end && *auth_end != '/' && *auth_end != '?' && *auth_end != '#') {
        unsigned char c = (unsigned char)*auth_end;
        if (c <= ' ' || c == '\\' || c == '@') return false;
        auth_end++;
    }
    if (auth_end == p) return false;

    const char *host_start = p;
    const char *host_end = auth_end;
    int port = default_port;

    if (*p == '[') {
        host_start = p + 1;
        const char *rb = memchr(host_start, ']', (size_t)(auth_end - host_start));
        if (!rb || rb == host_start) return false;
        host_end = rb;
        if (rb + 1 < auth_end) {
            if (rb[1] != ':' || rb + 2 >= auth_end) return false;
            long parsed = 0;
            for (const char *q = rb + 2; q < auth_end; q++) {
                if (*q < '0' || *q > '9') return false;
                parsed = parsed * 10 + (*q - '0');
                if (parsed > 65535) return false;
            }
            if (parsed <= 0) return false;
            port = (int)parsed;
        }
    } else {
        const char *colon = memchr(p, ':', (size_t)(auth_end - p));
        if (colon) {
            host_end = colon;
            if (colon + 1 >= auth_end) return false;
            long parsed = 0;
            for (const char *q = colon + 1; q < auth_end; q++) {
                if (*q < '0' || *q > '9') return false;
                parsed = parsed * 10 + (*q - '0');
                if (parsed > 65535) return false;
            }
            if (parsed <= 0) return false;
            port = (int)parsed;
        }
    }

    if (port != default_port) return false;

    size_t host_len = (size_t)(host_end - host_start);
    if (host_len == 0 || host_len >= host_cap) return false;
    memcpy(host_out, host_start, host_len);
    host_out[host_len] = '\0';
    *port_out = port;
    return true;
}

static struct curl_slist *cwist_cert_resolve_and_pin(const char *url) {
    char host[256];
    int port = 0;
    if (!cwist_cert_url_parse_host_port(url, host, sizeof(host), &port)) return NULL;

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) return NULL;

    char pinned_ip[INET6_ADDRSTRLEN] = {0};
    bool pinned_v6 = false;
    bool ok = true;

    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        if (cwist_cert_ip_is_blocked(ai->ai_addr)) {
            ok = false;
            break;
        }
        if (!pinned_ip[0]) {
            if (ai->ai_family == AF_INET) {
                const struct sockaddr_in *sin = (const struct sockaddr_in *)ai->ai_addr;
                if (inet_ntop(AF_INET, &sin->sin_addr, pinned_ip, sizeof(pinned_ip))) {
                    pinned_v6 = false;
                }
            } else if (ai->ai_family == AF_INET6) {
                const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)ai->ai_addr;
                if (inet_ntop(AF_INET6, &sin6->sin6_addr, pinned_ip, sizeof(pinned_ip))) {
                    pinned_v6 = true;
                }
            }
        }
    }
    freeaddrinfo(res);

    if (!ok || !pinned_ip[0]) return NULL;

    bool host_is_v6 = strchr(host, ':') != NULL;
    char resolve_entry[512];
    int n;
    if (host_is_v6 && pinned_v6) {
        n = snprintf(resolve_entry, sizeof(resolve_entry), "[%s]:%d:[%s]", host, port, pinned_ip);
    } else if (host_is_v6) {
        n = snprintf(resolve_entry, sizeof(resolve_entry), "[%s]:%d:%s", host, port, pinned_ip);
    } else if (pinned_v6) {
        n = snprintf(resolve_entry, sizeof(resolve_entry), "%s:%d:[%s]", host, port, pinned_ip);
    } else {
        n = snprintf(resolve_entry, sizeof(resolve_entry), "%s:%d:%s", host, port, pinned_ip);
    }
    if (n <= 0 || (size_t)n >= sizeof(resolve_entry)) return NULL;

    return curl_slist_append(NULL, resolve_entry);
}

/**
 * @brief libcurl write callback that appends response bytes to a fetch buffer.
 *
 * Grows the buffer geometrically up to CWIST_AIA_MAX_RESPONSE_BYTES. Any
 * failure (size overflow, size cap exceeded, or realloc failure) aborts the
 * transfer by returning a short count.
 *
 * @param ptr incoming data bytes.
 * @param size size of each element.
 * @param nmemb number of elements.
 * @param userdata pointer to cwist_cert_fetch_buffer.
 * @return number of bytes consumed (size * nmemb) on success, 0 on failure.
 */
static size_t cwist_cert_fetch_write_cb(void *ptr, size_t size, size_t nmemb, void *userdata) {
    if (size != 0 && nmemb > SIZE_MAX / size) return 0;

    size_t total = size * nmemb;
    if (total == 0) return 0;
    cwist_cert_fetch_buffer *buf = (cwist_cert_fetch_buffer *)userdata;
    if (total > CWIST_AIA_MAX_RESPONSE_BYTES || buf->len > CWIST_AIA_MAX_RESPONSE_BYTES - total) {
        return 0;
    }

    size_t need = buf->len + total;
    if (need > buf->cap) {
        size_t new_cap = buf->cap ? buf->cap * 2 : 4096;
        while (new_cap < need) {
            if (new_cap > CWIST_AIA_MAX_RESPONSE_BYTES / 2) {
                new_cap = CWIST_AIA_MAX_RESPONSE_BYTES;
                break;
            }
            new_cap *= 2;
        }

        uint8_t *tmp = (uint8_t *)cwist_realloc(buf->data, new_cap);
        if (!tmp) return 0;
        buf->data = tmp;
        buf->cap = new_cap;
    }

    memcpy(buf->data + buf->len, ptr, total);
    buf->len += total;
    return total;
}

/**
 * @brief Fetch a certificate (or certificate container) over HTTP(S).
 *
 * Only http/https URLs whose resolved addresses are all public unicast are
 * accepted. Automatic redirects are disabled and each redirect hop (up to
 * CWIST_AIA_MAX_REDIRECTS) is re-validated and pinned via CURLOPT_RESOLVE to
 * prevent SSRF and DNS rebinding (#1706).
 *
 * @param url http or https URL to fetch.
 * @param out fetch buffer to fill; must not be NULL.
 * @return true on success, false on failure.
 */
static bool cwist_fetch_cert_url(const char *url, cwist_cert_fetch_buffer *out,
                                 uint64_t deadline_ms) {
    if (!cwist_url_has_http_scheme(url) || !out) return false;
    memset(out, 0, sizeof(*out));

    char *current_url = cwist_strdup(url);
    if (!current_url) return false;

    bool ok = false;
    cwist_curl_global_acquire();

    for (int hop = 0; hop <= CWIST_AIA_MAX_REDIRECTS; hop++) {
        if (!cwist_url_has_http_scheme(current_url)) break;

        long timeout_ms = CWIST_AIA_TIMEOUT_MS;
        long connect_timeout_ms = CWIST_AIA_CONNECT_TIMEOUT_MS;
        if (deadline_ms > 0) {
            long rem_ms = cwist_aia_remaining_ms(deadline_ms);
            if (rem_ms <= 0) break;
            if (rem_ms < timeout_ms) timeout_ms = rem_ms;
            if (rem_ms < connect_timeout_ms) connect_timeout_ms = rem_ms;
        }

        bool from_https = cwist_url_has_https_scheme(current_url);

        struct curl_slist *resolve = cwist_cert_resolve_and_pin(current_url);
        if (!resolve) break;

        CURL *curl = curl_easy_init();
        if (!curl) {
            curl_slist_free_all(resolve);
            break;
        }

        cwist_free(out->data);
        memset(out, 0, sizeof(*out));

        curl_easy_setopt(curl, CURLOPT_URL, current_url);
        curl_easy_setopt(curl, CURLOPT_PROXY, "");
        curl_easy_setopt(curl, CURLOPT_NOPROXY, "*");
        curl_easy_setopt(curl, CURLOPT_RESOLVE, resolve);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, connect_timeout_ms);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "CWIST-TLS-AIA/1.0");
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, cwist_cert_fetch_write_cb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, out);
#if LIBCURL_VERSION_NUM >= 0x075500
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#elif defined(CURLOPT_PROTOCOLS)
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif

        CURLcode code = curl_easy_perform(curl);
        long status = 0;
        char *redirect_url = NULL;
        if (code == CURLE_OK) {
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
            if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
                curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &redirect_url);
                if (redirect_url && redirect_url[0]) {
                    bool redirect_allowed =
                        cwist_url_has_http_scheme(redirect_url) &&
                        (!from_https || cwist_url_has_https_scheme(redirect_url));
                    char *next_url = redirect_allowed ? cwist_strdup(redirect_url) : NULL;
                    curl_easy_cleanup(curl);
                    curl_slist_free_all(resolve);
                    cwist_free(current_url);
                    current_url = next_url;
                    if (!current_url) break;
                    continue;
                }
            }
        }

        curl_easy_cleanup(curl);
        curl_slist_free_all(resolve);

        if (code == CURLE_OK && status >= 200 && status < 300 && out->len > 0) {
            ok = true;
        }
        break;
    }

    cwist_curl_global_release();
    cwist_free(current_url);

    if (!ok) {
        cwist_free(out->data);
        memset(out, 0, sizeof(*out));
        return false;
    }
    return true;
}

/**
 * @brief Parse a single DER-encoded X.509 certificate.
 *
 * OpenSSL error state is cleared before returning NULL on parse failure.
 *
 * @param data DER certificate bytes.
 * @param len length of @p data.
 * @return newly allocated stack containing one X509 (caller frees), or NULL.
 */
static STACK_OF(X509) * cwist_parse_der_x509(const uint8_t *data, size_t len) {
    if (!data || len == 0 || len > LONG_MAX) return NULL;

    const uint8_t *p = data;
    X509 *cert = d2i_X509(NULL, &p, (long)len);
    if (!cert) {
        ERR_clear_error();
        return NULL;
    }

    STACK_OF(X509) *certs = sk_X509_new_null();
    if (!certs || !sk_X509_push(certs, cert)) {
        X509_free(cert);
        sk_X509_free(certs);
        return NULL;
    }
    return certs;
}

/**
 * @brief Parse PEM-encoded X.509 certificates.
 *
 * Reads every PEM certificate from the buffer. OpenSSL error state is
 * cleared before returning.
 *
 * @param data PEM certificate text.
 * @param len length of @p data.
 * @return newly allocated stack of X509 (caller frees), or NULL if none
 *         could be parsed.
 */
static STACK_OF(X509) * cwist_parse_pem_x509(const uint8_t *data, size_t len) {
    if (!data || len == 0 || len > INT_MAX) return NULL;

    BIO *bio = BIO_new_mem_buf(data, (int)len);
    if (!bio) return NULL;

    STACK_OF(X509) *certs = sk_X509_new_null();
    if (!certs) {
        BIO_free(bio);
        return NULL;
    }

    X509 *cert = NULL;
    while ((cert = PEM_read_bio_X509(bio, NULL, NULL, NULL)) != NULL) {
        if (!sk_X509_push(certs, cert)) {
            X509_free(cert);
            sk_X509_pop_free(certs, X509_free);
            BIO_free(bio);
            return NULL;
        }
    }
    ERR_clear_error();
    BIO_free(bio);

    if (sk_X509_num(certs) == 0) {
        sk_X509_free(certs);
        return NULL;
    }
    return certs;
}

/**
 * @brief Parse a DER-encoded PKCS#7 container and extract its certificates.
 *
 * OpenSSL error state is cleared before returning NULL on failure.
 *
 * @param data DER PKCS#7 bytes.
 * @param len length of @p data.
 * @return newly allocated stack of X509 (caller frees), or NULL.
 */
static STACK_OF(X509) * cwist_parse_der_pkcs7(const uint8_t *data, size_t len) {
    if (!data || len == 0) return NULL;

    STACK_OF(X509) *certs = sk_X509_new_null();
    if (!certs) return NULL;

    CBS cbs;
    CBS_init(&cbs, data, len);
    if (!PKCS7_get_certificates(certs, &cbs) || sk_X509_num(certs) == 0) {
        ERR_clear_error();
        sk_X509_pop_free(certs, X509_free);
        return NULL;
    }

    return certs;
}

/**
 * @brief Parse a PEM-encoded PKCS#7 container and extract its certificates.
 *
 * OpenSSL error state is cleared before returning NULL on failure.
 *
 * @param data PEM PKCS#7 text.
 * @param len length of @p data.
 * @return newly allocated stack of X509 (caller frees), or NULL.
 */
static STACK_OF(X509) * cwist_parse_pem_pkcs7(const uint8_t *data, size_t len) {
    if (!data || len == 0 || len > INT_MAX) return NULL;

    BIO *bio = BIO_new_mem_buf(data, (int)len);
    if (!bio) return NULL;

    STACK_OF(X509) *certs = sk_X509_new_null();
    if (!certs) {
        BIO_free(bio);
        return NULL;
    }

    if (!PKCS7_get_PEM_certificates(certs, bio) || sk_X509_num(certs) == 0) {
        ERR_clear_error();
        sk_X509_pop_free(certs, X509_free);
        BIO_free(bio);
        return NULL;
    }

    BIO_free(bio);
    return certs;
}

/**
 * @brief Try each supported certificate container format in turn.
 *
 * Attempts, in order: DER X.509, PEM X.509, DER PKCS#7, PEM PKCS#7.
 *
 * @param data raw certificate bytes of unknown encoding.
 * @param len length of @p data.
 * @return newly allocated stack of X509 from the first format that parses
 *         (caller frees), or NULL if none matched.
 */
static STACK_OF(X509) * cwist_parse_certificates(const uint8_t *data, size_t len) {
    STACK_OF(X509) *certs = cwist_parse_der_x509(data, len);
    if (certs) return certs;

    certs = cwist_parse_pem_x509(data, len);
    if (certs) return certs;

    certs = cwist_parse_der_pkcs7(data, len);
    if (certs) return certs;

    return cwist_parse_pem_pkcs7(data, len);
}

/**
 * @brief Check whether @p issuer is a valid issuing CA for @p subject.
 *
 * Rejects identical certificates, non-CA issuers, name/constraint
 * mismatches, and signatures that do not verify with the issuer's public
 * key. No reference counts are changed.
 *
 * @param issuer candidate issuer certificate.
 * @param subject candidate subject (child) certificate.
 * @return true if @p issuer validly signed @p subject, false otherwise.
 */
static bool cwist_x509_is_valid_issuer(X509 *issuer, X509 *subject) {
    if (!issuer || !subject || X509_cmp(issuer, subject) == 0) return false;
    if (X509_check_ca(issuer) != 1) return false;
    if (X509_check_issued(issuer, subject) != X509_V_OK) return false;

    EVP_PKEY *issuer_key = X509_get0_pubkey(issuer);
    return issuer_key && X509_verify(subject, issuer_key) == 1;
}

/**
 * @brief Find the first certificate in @p candidates that validly issued
 *        @p subject.
 *
 * The returned pointer is borrowed from @p candidates; no reference count
 * is incremented.
 *
 * @param subject certificate whose issuer is sought.
 * @param candidates stack of candidate issuer certificates.
 * @return matching issuer certificate, or NULL if none qualifies.
 */
static X509 *cwist_find_issuer(X509 *subject, STACK_OF(X509) * candidates) {
    if (!subject || !candidates) return NULL;

    for (size_t i = 0; i < sk_X509_num(candidates); i++) {
        X509 *candidate = sk_X509_value(candidates, i);
        if (cwist_x509_is_valid_issuer(candidate, subject)) {
            return candidate;
        }
    }
    return NULL;
}

/**
 * @brief Check whether @p cert is already present in the SSL_CTX chain.
 *
 * Compares against both the leaf certificate and the extra chain
 * certificates. Returned pointers are borrowed; no reference counts change.
 *
 * @param ssl_ctx SSL context to inspect.
 * @param cert certificate to look for.
 * @return true if an identical certificate is already installed, false
 *         otherwise.
 */
static bool cwist_ctx_contains_cert(SSL_CTX *ssl_ctx, X509 *cert) {
    if (!ssl_ctx || !cert) return false;

    X509 *leaf = SSL_CTX_get0_certificate(ssl_ctx);
    if (leaf && X509_cmp(leaf, cert) == 0) return true;

    STACK_OF(X509) *chain = NULL;
    if (SSL_CTX_get0_chain_certs(ssl_ctx, &chain) == 1 && chain) {
        for (size_t i = 0; i < sk_X509_num(chain); i++) {
            if (X509_cmp(sk_X509_value(chain, i), cert) == 0) return true;
        }
    }
    return false;
}

/**
 * @brief Return the last certificate in the SSL_CTX chain.
 *
 * The returned pointer is borrowed from the SSL_CTX; no reference count
 * is incremented. If no extra chain certificates are set, the leaf
 * certificate is returned.
 *
 * @param ssl_ctx SSL context to inspect.
 * @return chain-tail certificate, or NULL if @p ssl_ctx has no certificate.
 */
static X509 *cwist_ctx_chain_tail(SSL_CTX *ssl_ctx) {
    if (!ssl_ctx) return NULL;

    STACK_OF(X509) *chain = NULL;
    if (SSL_CTX_get0_chain_certs(ssl_ctx, &chain) == 1 && chain && sk_X509_num(chain) > 0) {
        return sk_X509_value(chain, sk_X509_num(chain) - 1);
    }
    return SSL_CTX_get0_certificate(ssl_ctx);
}

/**
 * @brief Check whether a certificate is self-signed (self-issued and its
 *        signature verifies with its own public key).
 *
 * @param cert certificate to test.
 * @return true if @p cert is NULL (treated as end of chain) or self-signed,
 *         false otherwise.
 */
static bool cwist_x509_is_self_signed(X509 *cert) {
    if (!cert) return true;
    if (X509_NAME_cmp(X509_get_subject_name(cert), X509_get_issuer_name(cert)) != 0) {
        return false;
    }

    EVP_PKEY *key = X509_get0_pubkey(cert);
    return key && X509_verify(cert, key) == 1;
}

/**
 * @brief Extract an http/https caIssuers URI from an ACCESS_DESCRIPTION.
 *
 * Only ad_caIssuers entries whose location is a GEN_URI without embedded
 * NUL bytes and with an http/https scheme are accepted.
 *
 * @param desc access description from a certificate's AIA extension.
 * @return newly allocated NUL-terminated URL string (caller frees), or
 *         NULL if the entry is not a usable http/https URI.
 */
static char *cwist_dup_aia_uri(const ACCESS_DESCRIPTION *desc) {
    if (!desc || OBJ_obj2nid(desc->method) != NID_ad_ca_issuers || !desc->location) {
        return NULL;
    }

    int name_type = -1;
    ASN1_IA5STRING *uri = (ASN1_IA5STRING *)GENERAL_NAME_get0_value(desc->location, &name_type);
    if (name_type != GEN_URI || !uri) return NULL;

    int uri_len = ASN1_STRING_length(uri);
    if (uri_len <= 0) return NULL;

    const unsigned char *uri_data = ASN1_STRING_get0_data(uri);
    if (!uri_data || memchr(uri_data, '\0', (size_t)uri_len)) return NULL;

    char *url = (char *)cwist_alloc((size_t)uri_len + 1);
    if (!url) return NULL;
    memcpy(url, uri_data, (size_t)uri_len);
    url[uri_len] = '\0';

    if (!cwist_url_has_http_scheme(url)) {
        cwist_free(url);
        return NULL;
    }
    return url;
}

/**
 * @brief Fetch a certificate container from @p url and return an issuer of
 *        @p subject found within it.
 *
 * Fetches the URL, parses it in every supported format, and selects a
 * valid issuing certificate. On success the returned X509 owns one new
 * reference that the caller must free.
 *
 * @param url http/https URL to fetch.
 * @param subject certificate whose issuer is sought.
 * @return newly referenced issuer certificate (caller frees), or NULL.
 */
static X509 *cwist_fetch_issuer_from_url(const char *url, X509 *subject, uint64_t deadline_ms) {
    cwist_cert_fetch_buffer buf = {0};
    if (!cwist_fetch_cert_url(url, &buf, deadline_ms)) return NULL;

    STACK_OF(X509) *certs = cwist_parse_certificates(buf.data, buf.len);
    cwist_free(buf.data);
    if (!certs) return NULL;

    X509 *issuer = cwist_find_issuer(subject, certs);
    if (issuer && X509_up_ref(issuer) != 1) {
        issuer = NULL;
    }

    sk_X509_pop_free(certs, X509_free);
    return issuer;
}

/**
 * @brief Fetch an issuer certificate via the subject's AIA caIssuers URLs.
 *
 * Iterates the subject's Authority Information Access extension and tries
 * up to CWIST_AIA_MAX_URLS_PER_CERT http/https caIssuers URIs in order
 * within the remaining wall-clock budget until a valid issuer is found.
 * OpenSSL error state is cleared if no AIA extension is present. On
 * success the returned X509 owns one new reference that the caller must
 * free.
 *
 * @param subject certificate whose AIA extension should be consulted.
 * @param deadline_ms monotonic deadline in milliseconds (0 = no deadline).
 * @return newly referenced issuer certificate (caller frees), or NULL.
 */
static X509 *cwist_fetch_issuer_from_aia(X509 *subject, uint64_t deadline_ms) {
    if (!subject) return NULL;

    AUTHORITY_INFO_ACCESS *aia =
        (AUTHORITY_INFO_ACCESS *)X509_get_ext_d2i(subject, NID_info_access, NULL, NULL);
    if (!aia) {
        ERR_clear_error();
        return NULL;
    }

    X509 *issuer = NULL;
    size_t attempts = 0;
    for (size_t i = 0; i < sk_ACCESS_DESCRIPTION_num(aia); i++) {
        if (attempts >= CWIST_AIA_MAX_URLS_PER_CERT) break;
        if (deadline_ms > 0 && cwist_aia_remaining_ms(deadline_ms) <= 0) break;

        ACCESS_DESCRIPTION *desc = sk_ACCESS_DESCRIPTION_value(aia, i);
        char *url = cwist_dup_aia_uri(desc);
        if (!url) continue;

        attempts++;
        issuer = cwist_fetch_issuer_from_url(url, subject, deadline_ms);
        cwist_free(url);
        if (issuer) break;
    }

    AUTHORITY_INFO_ACCESS_free(aia);
    return issuer;
}
#endif /* !CWIST_TLS_MBEDTLS */

/** Bounded retention for the BoringSSL server-side session cache.
 *
 * BoringSSL's implicit cap is 20k entries per SSL_CTX (ssl.h
 * SSL_SESSION_CACHE_MAX_SIZE); nothing in CWIST called
 * SSL_CTX_sess_set_cache_size, so a deployment seeing TLS 1.2 session-ID
 * resumption could accumulate up to that per worker process with no bound it
 * could tune. The knob caps the cache on every server context. Measured
 * session-cache usage under wrk/ab/h2load and openssl s_client TLS 1.2 churn
 * is 0 (TLS 1.3 tickets are stateless and never enter the server cache), so
 * today this is retention hardening, not an RSS win. The cap is consulted on
 * session insert only: zero hot-path impact.
 *
 * @return The validated CWIST_TLS_SESS_CACHE_SIZE env override or 1024;
 *         cached after first read. 0 leaves the BoringSSL default uncapped.
 */
unsigned long cwist_tls_sess_cache_size(void) {
    static _Atomic long cached = -1;
    long v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *s = getenv("CWIST_TLS_SESS_CACHE_SIZE");
        if (s && *s) {
            char *end = NULL;
            long parsed = strtol(s, &end, 10);
            v = (end != s && parsed >= 0 && parsed <= 1048576L) ? parsed : 1024;
        } else {
            v = 1024;
        }
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return (unsigned long)v;
}

/**
 * @brief Autoload missing intermediate CA certificates into an SSL_CTX chain.
 *
 * Starting from the current chain tail, walks up the issuance path using AIA
 * caIssuers URLs until a self-signed (root) certificate is reached, the chain
 * depth limit (CWIST_AIA_MAX_CHAIN_DEPTH) is hit, or no issuer can be
 * fetched. Issuers that would duplicate a certificate already installed are
 * not added.
 *
 * @param ssl_ctx SSL context whose certificate chain should be completed.
 * @return number of intermediate certificates added (0 if none were needed or
 *         found), or -1 on error.
 */
#ifndef CWIST_TLS_MBEDTLS
int cwist_tls_autoload_intermediates(SSL_CTX *ssl_ctx) {
    if (!ssl_ctx) return -1;

    uint64_t deadline_ms = cwist_aia_deadline_ms(CWIST_AIA_TOTAL_BUDGET_MS);
    int added = 0;
    for (int depth = 0; depth < CWIST_AIA_MAX_CHAIN_DEPTH; depth++) {
        if (deadline_ms > 0 && cwist_aia_remaining_ms(deadline_ms) <= 0) break;

        X509 *tail = cwist_ctx_chain_tail(ssl_ctx);
        if (!tail || cwist_x509_is_self_signed(tail)) break;

        X509 *issuer = cwist_fetch_issuer_from_aia(tail, deadline_ms);
        if (!issuer) break;

        if (cwist_x509_is_self_signed(issuer)) {
            X509_free(issuer);
            break;
        }

        if (cwist_ctx_contains_cert(ssl_ctx, issuer)) {
            X509_free(issuer);
            break;
        }

        if (SSL_CTX_add1_chain_cert(ssl_ctx, issuer) != 1) {
            X509_free(issuer);
            return -1;
        }

        X509_free(issuer);
        added++;
    }

    return added;
}

#endif /* !CWIST_TLS_MBEDTLS */
