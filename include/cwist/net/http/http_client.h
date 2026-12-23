/**
 * @file http_client.h
 * @brief Unified HTTP/1.1 and HTTP/2 client using libcurl.
 *
 * Provides a CWIST-native wrapper around libcurl for synchronous
 * HTTP requests.  Supports connection reuse, Alt-Svc upgrade to HTTP/3,
 * redirects, and TLS via the system libcurl (linked against
 * BoringSSL + nghttp2). No cookie jar is kept between requests.
 */

#ifndef __CWIST_HTTP_CLIENT_H__
#define __CWIST_HTTP_CLIENT_H__

#include <cwist/net/http/http.h>
#include <cwist/sys/err/cwist_err.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Opaque HTTP client handle.
 *
 * Internally manages a pool of libcurl easy handles (default size 1,
 * configurable via cwist_http_client_set_pool_size()) backed by a shared
 * libcurl DNS, connection, and TLS session cache when pooled. Thread-safe:
 * a single client may be shared across threads for concurrent transfers.
 */
typedef struct cwist_http_client cwist_http_client;

/** @brief Maximum number of concurrent easy handles in a single client pool. */
#define CWIST_HTTP_CLIENT_MAX_POOL_SIZE 256

/** @name Lifecycle */
/** @{ */

/**
 * @brief Create a new HTTP client.
 *
 * Initializes libcurl global state on first call (ref-counted).
 */
cwist_http_client *cwist_http_client_create(void);

/**
 * @brief Destroy an HTTP client and release all associated resources.
 */
void cwist_http_client_destroy(cwist_http_client *client);

/** @} */

/** @name Configuration */
/** @{ */

/**
 * @brief Enable or disable automatic redirect following.
 * @param client Client handle.
 * @param follow Non-zero to follow redirects (default: 1).
 *
 * Redirects are not followed for requests with custom headers, preventing
 * application credentials from being forwarded to another origin.
 */
void cwist_http_client_set_follow_redirects(cwist_http_client *client, int follow);

/**
 * @brief Set request timeout in milliseconds.
 * @param client Client handle.
 * @param timeout_ms Timeout value, 0 for no timeout (default: 30000).
 */
void cwist_http_client_set_timeout_ms(cwist_http_client *client, int timeout_ms);

/**
 * @brief Set TCP/TLS connection timeout in milliseconds.
 * @param client     Client handle.
 * @param timeout_ms Connection timeout in milliseconds, 0 for libcurl default.
 *                   Negative values are ignored.
 */
void cwist_http_client_set_connect_timeout_ms(cwist_http_client *client, long timeout_ms);

/**
 * @brief Configure an outbound HTTP/HTTPS/SOCKS proxy URL.
 *
 * Pass NULL to clear a previously configured proxy. Rejects empty URLs or
 * strings containing control characters (CR/LF/CTLs).
 *
 * @param client    Client handle.
 * @param proxy_url Proxy URL (e.g. "http://127.0.0.1:8080"), or NULL to clear.
 * @return CWIST_ERR_INT16 with err_i16 == 0 on success, -1 on failure.
 */
cwist_error_t cwist_http_client_set_proxy(cwist_http_client *client, const char *proxy_url);

/**
 * @brief Configure a client TLS certificate and optional private key (mTLS).
 *
 * Pass both @p cert_path and @p key_path as NULL to clear any configured
 * client certificate. Passing @p cert_path alone is permitted when the PEM
 * file contains both certificate and private key; passing @p key_path without
 * @p cert_path is rejected.
 *
 * @param client    Client handle.
 * @param cert_path Filesystem path to the client certificate PEM, or NULL.
 * @param key_path  Filesystem path to the client private key PEM, or NULL.
 * @return CWIST_ERR_INT16 with err_i16 == 0 on success, -1 on failure.
 */
cwist_error_t cwist_http_client_set_client_cert(cwist_http_client *client, const char *cert_path,
                                                const char *key_path);

/**
 * @brief Allow file:// requests only below a configured directory.
 *
 * File URLs are rejected by default. The root is canonicalized when set, and
 * each requested file must resolve inside it. Pass NULL to disable file URLs.
 * @return 0 on success, -1 for an invalid client, root, or unsupported host.
 */
int cwist_http_client_set_file_root(cwist_http_client *client, const char *root_dir);

/**
 * @brief Set path to CA bundle for TLS verification.
 * @param client Client handle.
 * @param path Filesystem path to PEM CA bundle, or NULL for system default.
 */
void cwist_http_client_set_ca_bundle(cwist_http_client *client, const char *path);

/**
 * @brief Enable or disable Alt-Svc caching for HTTP/3 upgrade.
 *
 * When enabled, libcurl caches Alt-Svc responses and may transparently
 * upgrade HTTP/2 connections to HTTP/3 on subsequent requests.
 *
 * @param client Client handle.
 * @param enabled Non-zero to enable (default: 0).
 */
void cwist_http_client_enable_altsvc(cwist_http_client *client, int enabled);

/**
 * @brief Set Alt-Svc cache database file path.
 *
 * If set, Alt-Svc entries are persisted across process restarts.
 *
 * @param client Client handle.
 * @param path Filesystem path, or NULL for in-memory only.
 */
void cwist_http_client_set_altsvc_db(cwist_http_client *client, const char *path);

/**
 * @brief Configure the maximum number of concurrent pooled libcurl handles.
 *
 * By default a client uses a pool size of 1 (serialized requests). Increasing
 * @p max_conns enables parallel requests across threads using a bounded pool
 * of reusable libcurl easy handles backed by a shared CURLSH DNS, connection,
 * and TLS session cache.
 *
 * @param client    Client handle.
 * @param max_conns Maximum concurrent handles (1..CWIST_HTTP_CLIENT_MAX_POOL_SIZE).
 * @return 0 on success, -1 on invalid arguments or allocation failure.
 */
int cwist_http_client_set_pool_size(cwist_http_client *client, size_t max_conns);

/**
 * @brief Return the configured maximum pool size for @p client, or 0 if NULL.
 */
size_t cwist_http_client_get_pool_size(cwist_http_client *client);

/** @} */

/** @name Request Execution */
/** @{ */

/**
 * @brief Perform a synchronous HTTP request.
 *
 * The request is executed using libcurl's easy interface.  HTTP/2
 * multiplexing is used automatically when the server supports it.
 * If Alt-Svc is enabled and the server previously advertised h3,
 * libcurl may upgrade to HTTP/3 transparently.
 *
 * @param client    Client handle.
 * @param url       Fully-qualified URL (e.g. "https://example.com/path").
 * @param method    HTTP method enum.
 * @param headers   Optional request headers linked list (may be NULL).
 * @param body      Optional request body (may be NULL).
 * @param body_len  Length of @p body in bytes.
 * @param out_response  Output pointer for the parsed response.  Caller
 *                      must destroy with cwist_http_response_destroy().
 * @return CWIST error, err_i16 == 0 on success.
 */
cwist_error_t cwist_http_client_request(cwist_http_client *client, const char *url,
                                        cwist_http_method_t method, cwist_http_header_node *headers,
                                        const char *body, size_t body_len,
                                        cwist_http_response **out_response);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
