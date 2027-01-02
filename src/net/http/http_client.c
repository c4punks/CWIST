/**
 * @file http_client.c
 * @brief libcurl-based HTTP/1.1 and HTTP/2 client for CWIST.
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <cwist/net/http/http_client.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/sys/err/cwist_err.h>
#include "curl_global.h"
#include "http_client_file.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <curl/curl.h>
#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <sys/stat.h>
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/* ------------------------------------------------------------------ */
/* Response accumulator                                               */
/* ------------------------------------------------------------------ */

typedef struct {
    char *data;
    size_t size;
    size_t cap;
} response_body_t;

typedef struct {
    cwist_http_header_node *headers;
    long status_code;
    int header_count;
    bool oom;
} response_headers_t;

/**
 * @brief libcurl write callback that accumulates the response body into a growable buffer.
 *
 * Grows the buffer geometrically with realloc. If the accumulated body would
 * exceed CWIST_HTTP_MAX_BODY_SIZE or memory allocation fails, the transfer is
 * aborted by returning a short count (0).
 *
 * @param contents pointer to the chunk of response data delivered by libcurl.
 * @param size     size of each element (per libcurl contract).
 * @param nmemb    number of elements (per libcurl contract).
 * @param userp    pointer to response_body_t accumulator.
 * @return number of bytes consumed; a value different from size*nmemb aborts
 *         the transfer.
 */
static size_t write_callback(void *contents, size_t size, size_t nmemb, void *userp) {
    if (size && nmemb > SIZE_MAX / size) return 0;
    size_t total = size * nmemb;
    if (total == 0) return 0;
    response_body_t *body = (response_body_t *)userp;
    /* Refuse bodies larger than the server-side cap to prevent an OOM DoS
     * from a malicious or misbehaving server. */
    if (total > CWIST_HTTP_MAX_BODY_SIZE - body->size) return 0;
    size_t need = body->size + total;
    if (need > body->cap) {
        size_t new_cap = body->cap ? body->cap * 2 : 4096;
        while (new_cap < need) new_cap *= 2;
        char *tmp = realloc(body->data, new_cap);
        if (!tmp) return 0;
        body->data = tmp;
        body->cap = new_cap;
    }
    memcpy(body->data + body->size, contents, total);
    body->size += total;
    return total;
}

/**
 * @brief libcurl header callback that collects response status and headers.
 *
 * Parses the HTTP status line to record the status code, and appends each
 * "Name: value" header as a new node (prepended to the list). A new status
 * line (redirect hop or 1xx interim reply) discards headers collected so
 * far, so only the final response's headers are kept. Header collection is
 * capped at 200 entries per response to limit resource use; allocation
 * failures are tolerated by skipping that header.
 *
 * @param ptr    pointer to the header line delivered by libcurl.
 * @param size   size of each element (per libcurl contract).
 * @param nmemb  number of elements (per libcurl contract).
 * @param userp  pointer to response_headers_t accumulator.
 * @return number of bytes consumed; 0 aborts the transfer (header cap hit).
 */
/* Strictly match HTTP status-line syntax (RFC 9112/9113/9114) so a crafted
 * header beginning with "HTTP/" cannot reset collected headers (#2166). */
static bool hc_parse_status_line(const char *line, size_t len, long *status_out) {
    if (len < 10 || memcmp(line, "HTTP/", 5) != 0) return false;
    size_t pos = 5;
    if (line[pos] == '1') {
        if (pos + 2 >= len || line[pos + 1] != '.' || !isdigit((unsigned char)line[pos + 2]))
            return false;
        pos += 3;
    } else if (line[pos] == '2' || line[pos] == '3') {
        pos += 1;
        if (pos + 1 < len && line[pos] == '.') {
            if (!isdigit((unsigned char)line[pos + 1])) return false;
            pos += 2;
        }
    } else {
        return false;
    }
    if (pos >= len || line[pos] != ' ') return false;
    pos++;
    if (pos + 3 > len || !isdigit((unsigned char)line[pos]) ||
        !isdigit((unsigned char)line[pos + 1]) || !isdigit((unsigned char)line[pos + 2]))
        return false;
    long code = (long)(line[pos] - '0') * 100 +
                (long)(line[pos + 1] - '0') * 10 +
                (long)(line[pos + 2] - '0');
    pos += 3;
    if (code < 100 || code > 599) return false;
    if (pos < len && line[pos] != ' ' && line[pos] != '\r' && line[pos] != '\n')
        return false;
    if (status_out) *status_out = code;
    return true;
}

static size_t header_callback(char *ptr, size_t size, size_t nmemb, void *userp) {
    if (size && nmemb > SIZE_MAX / size) return 0;
    size_t total = size * nmemb;
    response_headers_t *rh = (response_headers_t *)userp;

    /* Reject embedded NUL bytes before status-line or header parsing. */
    if (memchr(ptr, '\0', total) != NULL) return 0;

    /* libcurl sends headers as "Name: value\r\n" or "HTTP/1.1 200 OK\r\n" */
    long status_code = 0;
    if (hc_parse_status_line(ptr, total, &status_code)) {
        rh->status_code = status_code;
        /* Each status line starts a new response: a followed redirect hop
         * or a 1xx interim reply. Keep only the final response's headers,
         * and apply the header cap per response. */
        cwist_http_header_free_all(rh->headers);
        rh->headers = NULL;
        rh->header_count = 0;
        return total;
    }

    /* Guard against header-count exhaustion attacks. */
    if (rh->header_count >= 200) return 0;

    /* Find colon separator */
    char *colon = memchr(ptr, ':', total);
    if (!colon) return total;

    size_t name_len = (size_t)(colon - ptr);
    if (name_len == 0) return total;

    char *value = colon + 1;
    size_t value_len = total - name_len - 1;

    /* Trim leading spaces in value */
    while (value_len > 0 && isspace((unsigned char)*value)) {
        value++;
        value_len--;
    }
    /* Trim trailing whitespace (\r\n) */
    while (value_len > 0 && isspace((unsigned char)value[value_len - 1])) {
        value_len--;
    }

    cwist_scratch_t name_s CWIST_SCRATCH_DEFER = {0};
    char *name = cwist_scratch_alloc(&name_s, name_len + 1);
    if (!name) {
        rh->oom = true;
        return 0;
    }
    memcpy(name, ptr, name_len);
    name[name_len] = '\0';

    cwist_scratch_t val_s CWIST_SCRATCH_DEFER = {0};
    char *val = cwist_scratch_alloc(&val_s, value_len + 1);
    if (!val) {
        rh->oom = true;
        return 0;
    }
    memcpy(val, value, value_len);
    val[value_len] = '\0';

    cwist_http_header_node *node = cwist_alloc(sizeof(*node));
    if (!node) {
        rh->oom = true;
        return 0;
    }
    node->key = cwist_sstring_create();
    node->value = cwist_sstring_create();
    if (!node->key || !node->value) {
        cwist_sstring_destroy(node->key);
        cwist_sstring_destroy(node->value);
        cwist_free(node);
        rh->oom = true;
        return 0;
    }
    cwist_error_t key_err = cwist_sstring_assign(node->key, name);
    bool key_ok = cwist_error_is_ok(&key_err);
    cwist_error_dispose(&key_err);
    cwist_error_t value_err = cwist_sstring_assign(node->value, val);
    bool value_ok = cwist_error_is_ok(&value_err);
    cwist_error_dispose(&value_err);
    if (!key_ok || !value_ok) {
        cwist_sstring_destroy(node->key);
        cwist_sstring_destroy(node->value);
        cwist_free(node);
        rh->oom = true;
        return 0;
    }
    node->next = rh->headers;
    rh->headers = node;
    rh->header_count++;

    return total;
}

/* ------------------------------------------------------------------ */
/* Client handle & connection pool                                    */
/* ------------------------------------------------------------------ */

struct cwist_http_client {
    /* Guards configuration updates and pool checkout/checkin. Released before
     * curl_easy_perform() so pooled handles run concurrently across threads. */
    pthread_mutex_t lock;
    pthread_cond_t pool_cond;
    size_t pool_max;
    size_t pool_in_use;
    CURL **idle_handles;
    size_t idle_count;
    size_t idle_cap;
    CURLSH *share;
    pthread_mutex_t share_locks[CURL_LOCK_DATA_LAST];
    bool share_locks_init;
    bool destroying;
    int follow_redirects;
    int timeout_ms;
    long connect_timeout_ms;
    char *ca_bundle;
    int altsvc_enabled;
    char *altsvc_db;
    char *file_root;
    char *proxy_url;
    char *client_cert_path;
    char *client_key_path;
};

static void hc_share_lock_cb(CURL *handle, curl_lock_data data, curl_lock_access access,
                             void *userptr) {
    (void)handle;
    (void)access;
    cwist_http_client *client = (cwist_http_client *)userptr;
    if (!client || (int)data < 0 || data >= CURL_LOCK_DATA_LAST) return;
    pthread_mutex_lock(&client->share_locks[data]);
}

static void hc_share_unlock_cb(CURL *handle, curl_lock_data data, void *userptr) {
    (void)handle;
    cwist_http_client *client = (cwist_http_client *)userptr;
    if (!client || (int)data < 0 || data >= CURL_LOCK_DATA_LAST) return;
    pthread_mutex_unlock(&client->share_locks[data]);
}

static bool hc_init_share_locked(cwist_http_client *client) {
    if (client->share) return true;
    if (!client->share_locks_init) {
        for (int i = 0; i < (int)CURL_LOCK_DATA_LAST; i++) {
            if (pthread_mutex_init(&client->share_locks[i], NULL) != 0) {
                for (int j = 0; j < i; j++) pthread_mutex_destroy(&client->share_locks[j]);
                return false;
            }
        }
        client->share_locks_init = true;
    }
    CURLSH *sh = curl_share_init();
    if (!sh) return false;
    curl_share_setopt(sh, CURLSHOPT_LOCKFUNC, hc_share_lock_cb);
    curl_share_setopt(sh, CURLSHOPT_UNLOCKFUNC, hc_share_unlock_cb);
    curl_share_setopt(sh, CURLSHOPT_USERDATA, client);
    curl_share_setopt(sh, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
    curl_share_setopt(sh, CURLSHOPT_SHARE, CURL_LOCK_DATA_CONNECT);
    curl_share_setopt(sh, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
    client->share = sh;
    return true;
}

static void hc_cleanup_easy(CURL *curl, bool detach_share) {
    if (!curl) return;
    if (detach_share) {
        curl_easy_setopt(curl, CURLOPT_SHARE, NULL);
    }
    curl_easy_cleanup(curl);
}

/**
 * @brief Create a new HTTP client handle with default settings.
 *
 * Acquires the shared curl global state, then initializes a handle pool
 * (default capacity 1) with defaults: redirect following (max 10 hops), 30 s
 * timeout, TCP keepalive, automatic content decoding, and a CWIST user agent.
 *
 * @return new client handle, or NULL on allocation/curl init failure (the
 *         curl global reference is released in that case).
 */
cwist_http_client *cwist_http_client_create(void) {
    cwist_curl_global_acquire();

    cwist_http_client *client = cwist_alloc(sizeof(*client));
    if (!client) {
        cwist_curl_global_release();
        return NULL;
    }
    memset(client, 0, sizeof(*client));

    CURL *curl = curl_easy_init();
    if (!curl) {
        cwist_free(client);
        cwist_curl_global_release();
        return NULL;
    }
    CURL **handles = cwist_alloc(sizeof(CURL *));
    if (!handles) {
        curl_easy_cleanup(curl);
        cwist_free(client);
        cwist_curl_global_release();
        return NULL;
    }
    if (pthread_mutex_init(&client->lock, NULL) != 0) {
        cwist_free(handles);
        curl_easy_cleanup(curl);
        cwist_free(client);
        cwist_curl_global_release();
        return NULL;
    }
    if (pthread_cond_init(&client->pool_cond, NULL) != 0) {
        pthread_mutex_destroy(&client->lock);
        cwist_free(handles);
        curl_easy_cleanup(curl);
        cwist_free(client);
        cwist_curl_global_release();
        return NULL;
    }

    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 30000L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "CWIST-HTTP-Client/1.0");

    handles[0] = curl;
    client->idle_handles = handles;
    client->idle_count = 1;
    client->idle_cap = 1;
    client->pool_max = 1;
    client->pool_in_use = 0;

    client->follow_redirects = 1;
    client->timeout_ms = 30000;
    client->connect_timeout_ms = 0;

    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(client);
        cwist_gc_scope_disown(client->idle_handles);
    }
    return client;
}

/**
 * @brief Destroy a client handle and release all associated resources.
 *
 * Cleans up all pooled curl easy handles and the shared CURLSH cache, frees
 * configuration paths, frees the handle, and releases the shared curl global
 * reference. Safe to call with NULL.
 *
 * @param client client handle to destroy, or NULL.
 */
void cwist_http_client_destroy(cwist_http_client *client) {
    if (!client) return;
    pthread_mutex_lock(&client->lock);
    client->destroying = true;
    pthread_cond_broadcast(&client->pool_cond);
    while (client->pool_in_use > 0) {
        pthread_cond_wait(&client->pool_cond, &client->lock);
    }
    bool had_share = client->share != NULL;
    for (size_t i = 0; i < client->idle_count; i++) {
        hc_cleanup_easy(client->idle_handles[i], had_share);
    }
    client->idle_count = 0;
    cwist_free(client->idle_handles);
    client->idle_handles = NULL;
    if (client->share) {
        curl_share_cleanup(client->share);
        client->share = NULL;
    }
    if (client->share_locks_init) {
        for (int i = 0; i < (int)CURL_LOCK_DATA_LAST; i++) {
            pthread_mutex_destroy(&client->share_locks[i]);
        }
        client->share_locks_init = false;
    }
    cwist_free(client->ca_bundle);
    cwist_free(client->altsvc_db);
    cwist_free(client->file_root);
    cwist_free(client->proxy_url);
    cwist_free(client->client_cert_path);
    cwist_free(client->client_key_path);
    pthread_mutex_unlock(&client->lock);

    pthread_cond_destroy(&client->pool_cond);
    pthread_mutex_destroy(&client->lock);
    cwist_free(client);
    cwist_curl_global_release();
}

int cwist_http_client_set_pool_size(cwist_http_client *client, size_t max_conns) {
    if (!client || max_conns == 0 || max_conns > CWIST_HTTP_CLIENT_MAX_POOL_SIZE) return -1;
    pthread_mutex_lock(&client->lock);
    if (client->destroying) {
        pthread_mutex_unlock(&client->lock);
        return -1;
    }
    if (max_conns > 1 && !hc_init_share_locked(client)) {
        pthread_mutex_unlock(&client->lock);
        return -1;
    }
    if (max_conns > client->idle_cap) {
        CURL **grown = cwist_realloc(client->idle_handles, max_conns * sizeof(CURL *));
        if (!grown) {
            pthread_mutex_unlock(&client->lock);
            return -1;
        }
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(grown);
        client->idle_handles = grown;
        client->idle_cap = max_conns;
    }
    client->pool_max = max_conns;
    bool had_share = client->share != NULL;
    while (client->idle_count > 0 && client->idle_count + client->pool_in_use > client->pool_max) {
        CURL *extra = client->idle_handles[--client->idle_count];
        hc_cleanup_easy(extra, had_share);
    }
    pthread_cond_broadcast(&client->pool_cond);
    pthread_mutex_unlock(&client->lock);
    return 0;
}

size_t cwist_http_client_get_pool_size(cwist_http_client *client) {
    if (!client) return 0;
    pthread_mutex_lock(&client->lock);
    size_t sz = client->pool_max;
    pthread_mutex_unlock(&client->lock);
    return sz;
}

/**
 * @brief Enable or disable automatic redirect following.
 *
 * @param client client handle.
 * @param follow non-zero to follow redirects, 0 to disable.
 */
void cwist_http_client_set_follow_redirects(cwist_http_client *client, int follow) {
    if (!client) return;
    pthread_mutex_lock(&client->lock);
    client->follow_redirects = follow;
    pthread_mutex_unlock(&client->lock);
}

/**
 * @brief Set the total request timeout in milliseconds.
 *
 * @param client     client handle.
 * @param timeout_ms timeout in milliseconds (applied to the whole transfer).
 */
void cwist_http_client_set_timeout_ms(cwist_http_client *client, int timeout_ms) {
    if (!client || timeout_ms < 0) return;
    pthread_mutex_lock(&client->lock);
    client->timeout_ms = timeout_ms;
    pthread_mutex_unlock(&client->lock);
}

static bool hc_option_string_ok(const char *s) {
    if (!s || !*s) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p < 0x20 || *p == 0x7f) return false;
    }
    return true;
}

static cwist_error_t hc_result(int16_t code) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = code;
    return err;
}

void cwist_http_client_set_connect_timeout_ms(cwist_http_client *client, long timeout_ms) {
    if (!client || timeout_ms < 0) return;
    pthread_mutex_lock(&client->lock);
    client->connect_timeout_ms = timeout_ms;
    pthread_mutex_unlock(&client->lock);
}

cwist_error_t cwist_http_client_set_proxy(cwist_http_client *client, const char *proxy_url) {
    if (!client) return hc_result(-1);
    if (!proxy_url) {
        pthread_mutex_lock(&client->lock);
        cwist_free(client->proxy_url);
        client->proxy_url = NULL;
        pthread_mutex_unlock(&client->lock);
        return hc_result(0);
    }
    if (!hc_option_string_ok(proxy_url)) return hc_result(-1);
    char *copy = cwist_strdup(proxy_url);
    if (!copy) return hc_result(-1);
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(copy);

    pthread_mutex_lock(&client->lock);
    cwist_free(client->proxy_url);
    client->proxy_url = copy;
    pthread_mutex_unlock(&client->lock);
    return hc_result(0);
}

cwist_error_t cwist_http_client_set_client_cert(cwist_http_client *client, const char *cert_path,
                                                const char *key_path) {
    if (!client) return hc_result(-1);
    if (!cert_path && !key_path) {
        pthread_mutex_lock(&client->lock);
        cwist_free(client->client_cert_path);
        cwist_free(client->client_key_path);
        client->client_cert_path = NULL;
        client->client_key_path = NULL;
        pthread_mutex_unlock(&client->lock);
        return hc_result(0);
    }
    if (!cert_path || !hc_option_string_ok(cert_path)) return hc_result(-1);
    if (key_path && !hc_option_string_ok(key_path)) return hc_result(-1);

    char *cert_copy = cwist_strdup(cert_path);
    if (!cert_copy) return hc_result(-1);
    char *key_copy = key_path ? cwist_strdup(key_path) : NULL;
    if (key_path && !key_copy) {
        cwist_free(cert_copy);
        return hc_result(-1);
    }
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(cert_copy);
        if (key_copy) cwist_gc_scope_disown(key_copy);
    }

    pthread_mutex_lock(&client->lock);
    cwist_free(client->client_cert_path);
    cwist_free(client->client_key_path);
    client->client_cert_path = cert_copy;
    client->client_key_path = key_copy;
    pthread_mutex_unlock(&client->lock);
    return hc_result(0);
}

static int cwist_http_client_set_file_root_locked(cwist_http_client *client, const char *root_dir) {
    if (!client) return -1;
    if (!root_dir) {
        cwist_free(client->file_root);
        client->file_root = NULL;
        return 0;
    }
#ifdef CWIST_BAREMETAL
    return -1;
#else
    char canonical[PATH_MAX];
    struct stat st;
    if (!realpath(root_dir, canonical) || stat(canonical, &st) != 0 || !S_ISDIR(st.st_mode))
        return -1;
    char *copy = cwist_strdup(canonical);
    if (!copy) return -1;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(copy);
    cwist_free(client->file_root);
    client->file_root = copy;
    return 0;
#endif
}

int cwist_http_client_set_file_root(cwist_http_client *client, const char *root_dir) {
    if (!client) return -1;
    pthread_mutex_lock(&client->lock);
    int rc = cwist_http_client_set_file_root_locked(client, root_dir);
    pthread_mutex_unlock(&client->lock);
    return rc;
}

/**
 * @brief Set the path to a custom CA certificate bundle for TLS verification.
 *
 * Replaces any previously set path. Pass NULL to fall back to libcurl's
 * default trust store.
 *
 * @param client client handle.
 * @param path   filesystem path to the CA bundle, or NULL.
 */
void cwist_http_client_set_ca_bundle(cwist_http_client *client, const char *path) {
    if (!client) return;
    char *copy = path ? cwist_strdup(path) : NULL;
    if (path && !copy) return;
    if (copy && cwist_full_gc_enabled()) cwist_gc_scope_disown(copy);
    pthread_mutex_lock(&client->lock);
    cwist_free(client->ca_bundle);
    client->ca_bundle = copy;
    pthread_mutex_unlock(&client->lock);
}

/**
 * @brief Enable or disable HTTP alternative services (H1/H2/H3 upgrade).
 *
 * When enabled, libcurl may advertise and switch to alternative services
 * for subsequent requests; requires a database path set via
 * cwist_http_client_set_altsvc_db.
 *
 * @param client  client handle.
 * @param enabled non-zero to enable alt-svc, 0 to disable.
 */
void cwist_http_client_enable_altsvc(cwist_http_client *client, int enabled) {
    if (!client) return;
    pthread_mutex_lock(&client->lock);
    client->altsvc_enabled = enabled;
    pthread_mutex_unlock(&client->lock);
}

/**
 * @brief Set the filesystem path of the alt-svc cache database.
 *
 * Replaces any previously set path. Pass NULL to clear it.
 *
 * @param client client handle.
 * @param path   path to the alt-svc cache file, or NULL.
 */
void cwist_http_client_set_altsvc_db(cwist_http_client *client, const char *path) {
    if (!client) return;
    char *copy = path ? cwist_strdup(path) : NULL;
    if (path && !copy) return;
    if (copy && cwist_full_gc_enabled()) cwist_gc_scope_disown(copy);
    pthread_mutex_lock(&client->lock);
    cwist_free(client->altsvc_db);
    client->altsvc_db = copy;
    pthread_mutex_unlock(&client->lock);
}

/* ------------------------------------------------------------------ */
/* Request execution                                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    int follow_redirects;
    int timeout_ms;
    long connect_timeout_ms;
    int altsvc_enabled;
    char *ca_bundle;
    char *altsvc_db;
    char *file_root;
    char *proxy_url;
    char *client_cert_path;
    char *client_key_path;
} hc_request_cfg_t;

static void hc_request_cfg_free(hc_request_cfg_t *cfg) {
    cwist_free(cfg->ca_bundle);
    cwist_free(cfg->altsvc_db);
    cwist_free(cfg->file_root);
    cwist_free(cfg->proxy_url);
    cwist_free(cfg->client_cert_path);
    cwist_free(cfg->client_key_path);
    memset(cfg, 0, sizeof(*cfg));
}

static bool hc_request_cfg_snapshot_locked(const cwist_http_client *client, hc_request_cfg_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->follow_redirects = client->follow_redirects;
    cfg->timeout_ms = client->timeout_ms;
    cfg->connect_timeout_ms = client->connect_timeout_ms;
    cfg->altsvc_enabled = client->altsvc_enabled;
    if (client->ca_bundle && !(cfg->ca_bundle = cwist_strdup(client->ca_bundle))) goto oom;
    if (client->altsvc_db && !(cfg->altsvc_db = cwist_strdup(client->altsvc_db))) goto oom;
    if (client->file_root && !(cfg->file_root = cwist_strdup(client->file_root))) goto oom;
    if (client->proxy_url && !(cfg->proxy_url = cwist_strdup(client->proxy_url))) goto oom;
    if (client->client_cert_path &&
        !(cfg->client_cert_path = cwist_strdup(client->client_cert_path)))
        goto oom;
    if (client->client_key_path &&
        !(cfg->client_key_path = cwist_strdup(client->client_key_path)))
        goto oom;
    return true;
oom:
    hc_request_cfg_free(cfg);
    return false;
}

static cwist_error_t http_client_perform_request(CURL *curl, CURLSH *share,
                                                 const hc_request_cfg_t *cfg, const char *url,
                                                 cwist_http_method_t method,
                                                 cwist_http_header_node *headers, const char *body,
                                                 size_t body_len,
                                                 cwist_http_response **out_response);

cwist_error_t cwist_http_client_request(cwist_http_client *client, const char *url,
                                        cwist_http_method_t method, cwist_http_header_node *headers,
                                        const char *body, size_t body_len,
                                        cwist_http_response **out_response) {
    if (!client || !url || !out_response) {
        return hc_result(-1);
    }
    *out_response = NULL;

    hc_request_cfg_t cfg;
    pthread_mutex_lock(&client->lock);
    if (client->destroying || !hc_request_cfg_snapshot_locked(client, &cfg)) {
        pthread_mutex_unlock(&client->lock);
        return hc_result(-1);
    }

    if (strncasecmp(url, "file://", 7) == 0) {
        pthread_mutex_unlock(&client->lock);
        cwist_error_t ferr = make_error(CWIST_ERR_INT16);
        ferr.error.err_i16 = cwist_http_client_file_request(url, method, cfg.timeout_ms,
                                                            cfg.file_root, out_response);
        hc_request_cfg_free(&cfg);
        return ferr;
    }

    while (!client->destroying && client->idle_count == 0 &&
           client->pool_in_use >= client->pool_max) {
        pthread_cond_wait(&client->pool_cond, &client->lock);
    }
    if (client->destroying) {
        pthread_mutex_unlock(&client->lock);
        hc_request_cfg_free(&cfg);
        return hc_result(-1);
    }

    CURL *curl = NULL;
    if (client->idle_count > 0) {
        curl = client->idle_handles[--client->idle_count];
    } else {
        curl = curl_easy_init();
        if (!curl) {
            pthread_mutex_unlock(&client->lock);
            hc_request_cfg_free(&cfg);
            return hc_result(-1);
        }
    }
    client->pool_in_use++;
    CURLSH *share = client->share;
    pthread_mutex_unlock(&client->lock);

    cwist_error_t err = http_client_perform_request(curl, share, &cfg, url, method, headers, body,
                                                    body_len, out_response);

    pthread_mutex_lock(&client->lock);
    bool returned_to_pool = false;
    if (!client->destroying && client->idle_count < client->pool_max &&
        client->idle_count < client->idle_cap) {
        client->idle_handles[client->idle_count++] = curl;
        curl = NULL;
        returned_to_pool = true;
    }
    bool had_share = client->share != NULL || share != NULL;
    if (returned_to_pool) {
        client->pool_in_use--;
        pthread_cond_signal(&client->pool_cond);
    }
    pthread_mutex_unlock(&client->lock);

    if (curl) {
        /* Keep pool_in_use elevated until hc_cleanup_easy() finishes detaching
         * CURLOPT_SHARE, so concurrent cwist_http_client_destroy() cannot free
         * client->share and client->share_locks[] underneath libcurl. */
        hc_cleanup_easy(curl, had_share);
        pthread_mutex_lock(&client->lock);
        client->pool_in_use--;
        pthread_cond_broadcast(&client->pool_cond);
        pthread_mutex_unlock(&client->lock);
    }
    hc_request_cfg_free(&cfg);
    return err;
}

static bool hc_header_name_ok(const char *s, size_t len) {
    if (!s || len == 0) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) continue;
        switch (c) {
        case '!':
        case '#':
        case '$':
        case '%':
        case '&':
        case '\'':
        case '*':
        case '+':
        case '-':
        case '.':
        case '^':
        case '_':
        case '`':
        case '|':
        case '~':
            break;
        default:
            return false;
        }
    }
    return true;
}

static bool hc_header_value_ok(const char *s, size_t len) {
    if (!s) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if ((c < 0x20 && c != '\t') || c == 0x7f) return false;
    }
    return true;
}

static bool hc_strcasestr_ascii(const char *haystack, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) return true;
    for (const char *p = haystack; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) return true;
    }
    return false;
}

/* True for credential- or session-bearing headers that libcurl cannot strip
 * selectively on cross-origin redirects; benign headers (Accept, Content-Type,
 * X-Request-Id, etc.) keep automatic redirect following enabled (#1868). */
static bool hc_header_is_sensitive(const char *name) {
    if (!name) return false;
    if (strcasecmp(name, "Authorization") == 0 ||
        strcasecmp(name, "Proxy-Authorization") == 0 ||
        strcasecmp(name, "Cookie") == 0) {
        return true;
    }
    return hc_strcasestr_ascii(name, "auth") || hc_strcasestr_ascii(name, "token") ||
           hc_strcasestr_ascii(name, "secret") || hc_strcasestr_ascii(name, "api-key") ||
           hc_strcasestr_ascii(name, "api_key") || hc_strcasestr_ascii(name, "apikey") ||
           hc_strcasestr_ascii(name, "access-key") || hc_strcasestr_ascii(name, "access_key") ||
           hc_strcasestr_ascii(name, "accesskey") || hc_strcasestr_ascii(name, "credential") ||
           hc_strcasestr_ascii(name, "cookie") || hc_strcasestr_ascii(name, "session") ||
           hc_strcasestr_ascii(name, "password") || hc_strcasestr_ascii(name, "jwt") ||
           hc_strcasestr_ascii(name, "signature") || hc_strcasestr_ascii(name, "x-key") ||
           hc_strcasestr_ascii(name, "x_key");
}

typedef struct {
    const char *data;
    size_t len;
    size_t offset;
} hc_upload_body_t;

static size_t hc_upload_read_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    hc_upload_body_t *u = (hc_upload_body_t *)userdata;
    if (!u || !u->data || u->offset >= u->len) return 0;
    size_t cap = size * nmemb;
    size_t rem = u->len - u->offset;
    size_t take = cap < rem ? cap : rem;
    memcpy(ptr, u->data + u->offset, take);
    u->offset += take;
    return take;
}

static int hc_upload_seek_cb(void *userdata, curl_off_t offset, int origin) {
    hc_upload_body_t *u = (hc_upload_body_t *)userdata;
    if (!u || origin != SEEK_SET || offset < 0 || (uint64_t)offset > (uint64_t)u->len)
        return CURL_SEEKFUNC_FAIL;
    u->offset = (size_t)offset;
    return CURL_SEEKFUNC_OK;
}

static cwist_error_t http_client_perform_request(CURL *curl, CURLSH *share,
                                                 const hc_request_cfg_t *cfg, const char *url,
                                                 cwist_http_method_t method,
                                                 cwist_http_header_node *headers, const char *body,
                                                 size_t body_len,
                                                 cwist_http_response **out_response) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!curl || !cfg || !url || !out_response) {
        err.error.err_i16 = -1;
        return err;
    }

    *out_response = NULL;

    /* Reset handle for reuse */
    curl_easy_reset(curl);

    /* Attach shared DNS/connection/TLS-session cache if pooled */
    if (share) {
        curl_easy_setopt(curl, CURLOPT_SHARE, share);
    }

    /* Re-apply persistent settings after reset */
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, cfg->follow_redirects ? 1L : 0L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
#if LIBCURL_VERSION_NUM >= 0x075500 /* CURLOPT_PROTOCOLS_STR is an enum, not a macro */
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#else
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, (long)cfg->timeout_ms);
    if (cfg->connect_timeout_ms > 0) {
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, cfg->connect_timeout_ms);
    }
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "CWIST-HTTP-Client/1.0");
    if (cfg->ca_bundle) {
        curl_easy_setopt(curl, CURLOPT_CAINFO, cfg->ca_bundle);
    }
    if (cfg->proxy_url) {
        curl_easy_setopt(curl, CURLOPT_PROXY, cfg->proxy_url);
    }
    if (cfg->client_cert_path) {
        curl_easy_setopt(curl, CURLOPT_SSLCERT, cfg->client_cert_path);
    }
    if (cfg->client_key_path) {
        curl_easy_setopt(curl, CURLOPT_SSLKEY, cfg->client_key_path);
    }
    if (cfg->altsvc_enabled) {
        curl_easy_setopt(curl, CURLOPT_ALTSVC_CTRL,
                         (long)(CURLALTSVC_H1 | CURLALTSVC_H2 | CURLALTSVC_H3));
        curl_easy_setopt(curl, CURLOPT_ALTSVC, cfg->altsvc_db);
    }

    /* URL */
    curl_easy_setopt(curl, CURLOPT_URL, url);

    /* Method */
    const char *method_str = cwist_http_method_to_string(method);
    const bool is_put = strcmp(method_str, "PUT") == 0;
    if (strcmp(method_str, "GET") == 0) {
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    } else if (strcmp(method_str, "POST") == 0) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
    } else if (is_put) {
        curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
    } else if (strcmp(method_str, "DELETE") == 0) {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "DELETE");
    } else if (strcmp(method_str, "PATCH") == 0) {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PATCH");
    } else if (strcmp(method_str, "HEAD") == 0) {
        curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    } else if (strcmp(method_str, "OPTIONS") == 0) {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "OPTIONS");
    } else {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method_str);
    }

    /* Request headers */
    struct curl_slist *curl_headers = NULL;
    bool has_sensitive_header = false;
    cwist_http_header_node *node = headers;
    while (node) {
        if (node->key && node->key->data && node->value && node->value->data) {
            size_t nlen = node->key->size;
            size_t vlen = node->value->size;
            if (!hc_header_name_ok(node->key->data, nlen) ||
                !hc_header_value_ok(node->value->data, vlen) ||
                node->key->data[nlen] != '\0' || node->value->data[vlen] != '\0') {
                curl_slist_free_all(curl_headers);
                err.error.err_i16 = -1;
                return err;
            }
            if (hc_header_is_sensitive(node->key->data)) {
                has_sensitive_header = true;
            }
            /* libcurl drops "Name: " (nothing after the colon) as a request
             * to remove the header; "Name;" is its syntax for an empty value. */
            bool empty = node->value->data[strspn(node->value->data, " \t")] == '\0';
            const char *value = empty ? "" : node->value->data;
            const char *sep = empty ? ";" : ": ";
            int needed = snprintf(NULL, 0, "%s%s%s", node->key->data, sep, value);
            char *header_line = needed >= 0 ? cwist_alloc((size_t)needed + 1) : NULL;
            if (!header_line) {
                curl_slist_free_all(curl_headers);
                err.error.err_i16 = -1;
                return err;
            }
            snprintf(header_line, (size_t)needed + 1, "%s%s%s", node->key->data, sep, value);
            struct curl_slist *appended = curl_slist_append(curl_headers, header_line);
            cwist_free(header_line);
            if (!appended) {
                curl_slist_free_all(curl_headers);
                err.error.err_i16 = -1;
                return err;
            }
            curl_headers = appended;
        }
        node = node->next;
    }
    if (curl_headers) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, curl_headers);
        if (has_sensitive_header) {
            /* libcurl cannot filter arbitrary credential headers per redirect
             * origin; do not forward them automatically across redirects. */
            curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
        }
    }

    /* Request body */
    hc_upload_body_t upload_body = {.data = body, .len = body ? body_len : 0, .offset = 0};
    if (body && body_len > (size_t)INT64_MAX) {
        curl_slist_free_all(curl_headers);
        err.error.err_i16 = -1;
        return err;
    }
    if (is_put) {
        /* Use libcurl's native upload path instead of CURLOPT_CUSTOMREQUEST
         * so 302/303 redirects downgrade PUT to GET properly (#1868). */
        curl_easy_setopt(curl, CURLOPT_READFUNCTION, hc_upload_read_cb);
        curl_easy_setopt(curl, CURLOPT_READDATA, &upload_body);
        curl_easy_setopt(curl, CURLOPT_SEEKFUNCTION, hc_upload_seek_cb);
        curl_easy_setopt(curl, CURLOPT_SEEKDATA, &upload_body);
        curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, (curl_off_t)upload_body.len);
    } else if (body && body_len > 0) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)body_len);
        curl_easy_setopt(curl, CURLOPT_COPYPOSTFIELDS, body);
    } else if (strcmp(method_str, "POST") == 0) {
        /* Without POSTFIELDS libcurl reads the POST body from its default
         * read callback, which is stdin (#955). Send an empty body. */
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)0);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, "");
    }
    if (strcmp(method_str, "GET") == 0 && body && body_len > 0)
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "GET");
    if (strcmp(method_str, "HEAD") == 0) curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);

    /* Response accumulators */
    response_body_t resp_body = {0};
    response_headers_t resp_hdrs = {0};

    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp_body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &resp_hdrs);

    /* Prefer HTTP/2, allow downgrade to HTTP/1.1 */
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2_0);

    /* Perform */
    CURLcode res = curl_easy_perform(curl);

    /* Clean up request headers */
    if (curl_headers) {
        curl_slist_free_all(curl_headers);
    }

    if (res != CURLE_OK || resp_hdrs.oom) {
        free(resp_body.data);
        cwist_http_header_free_all(resp_hdrs.headers);
        err.error.err_i16 = -1;
        return err;
    }

    /* Build response object */
    cwist_http_response *response = cwist_http_response_create();
    if (!response) {
        free(resp_body.data);
        cwist_http_header_free_all(resp_hdrs.headers);
        err.error.err_i16 = -1;
        return err;
    }

    response->status_code = (cwist_http_status_t)resp_hdrs.status_code;
    if (resp_body.data && resp_body.size > 0) {
        cwist_error_t body_err =
            cwist_sstring_assign_len(response->body, resp_body.data, resp_body.size);
        if (!cwist_error_is_ok(&body_err)) {
            cwist_error_dispose(&body_err);
            free(resp_body.data);
            cwist_http_header_free_all(resp_hdrs.headers);
            cwist_http_response_destroy(response);
            err.error.err_i16 = -1;
            return err;
        }
        cwist_error_dispose(&body_err);
    }

    /* Transfer collected headers */
    response->headers = resp_hdrs.headers;

    /* Populate status text based on code */
    switch (response->status_code) {
        case CWIST_HTTP_OK: cwist_sstring_assign(response->status_text, "OK"); break;
        case CWIST_HTTP_CREATED: cwist_sstring_assign(response->status_text, "Created"); break;
        case CWIST_HTTP_NO_CONTENT:
            cwist_sstring_assign(response->status_text, "No Content");
            break;
        case CWIST_HTTP_BAD_REQUEST:
            cwist_sstring_assign(response->status_text, "Bad Request");
            break;
        case CWIST_HTTP_UNAUTHORIZED:
            cwist_sstring_assign(response->status_text, "Unauthorized");
            break;
        case CWIST_HTTP_FORBIDDEN: cwist_sstring_assign(response->status_text, "Forbidden"); break;
        case CWIST_HTTP_NOT_FOUND: cwist_sstring_assign(response->status_text, "Not Found"); break;
        case CWIST_HTTP_INTERNAL_ERROR:
            cwist_sstring_assign(response->status_text, "Internal Server Error");
            break;
        case CWIST_HTTP_NOT_IMPLEMENTED:
            cwist_sstring_assign(response->status_text, "Not Implemented");
            break;
        case CWIST_HTTP_SERVICE_UNAVAILABLE:
            cwist_sstring_assign(response->status_text, "Service Unavailable");
            break;
        default: cwist_sstring_assign(response->status_text, ""); break;
    }

    free(resp_body.data);
    *out_response = response;
    err.error.err_i16 = 0;
    return err;
}
