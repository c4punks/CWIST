/**
 * @file http.h
 * @brief HTTP Protocol Definitions and Helpers.
 */

#ifndef __CWIST_HTTP_H__
#define __CWIST_HTTP_H__

#include <cwist/core/sstring/sstring.h>
#include <cwist/sys/err/cwist_err.h>
#include <cwist/net/http/query.h>
#include <cwist/core/db/sql.h>
#include <cwist/sys/app/endpoint_opts.h>
#include <cwist/sys/app/big_dumb_reply.h>
#include <cwist/sys/io/reactor.h>
#include <stdint.h>
#include <cwist/sys/platform.h>
#ifndef CWIST_BAREMETAL
#include <netinet/in.h>
#include <sys/socket.h>
#else
struct sockaddr;
struct sockaddr_in;
struct sockaddr_in6;
#endif
#include <sys/types.h>
#include <stdio.h>
#include <stdlib.h>

long get_cpu_cores(void);
long get_optimal_thread_count(void);

struct cwist_app;
struct cwist_http_async_conn;

/** --- Enums --- */

typedef enum cwist_http_method_t {
    CWIST_HTTP_GET,
    CWIST_HTTP_POST,
    CWIST_HTTP_PUT,
    CWIST_HTTP_DELETE,
    CWIST_HTTP_PATCH,
    CWIST_HTTP_HEAD,
    CWIST_HTTP_OPTIONS,
    CWIST_HTTP_CONNECT,
    CWIST_HTTP_UNKNOWN
} cwist_http_method_t;

typedef enum cwist_http_status_t {
    /* 1xx Informational */
    CWIST_HTTP_CONTINUE = 100,
    CWIST_HTTP_SWITCHING_PROTOCOLS = 101,
    CWIST_HTTP_PROCESSING = 102,
    CWIST_HTTP_EARLY_HINTS = 103,
    /* 2xx Success */
    CWIST_HTTP_OK = 200,
    CWIST_HTTP_CREATED = 201,
    CWIST_HTTP_ACCEPTED = 202,
    CWIST_HTTP_NON_AUTHORITATIVE_INFORMATION = 203,
    CWIST_HTTP_NO_CONTENT = 204,
    CWIST_HTTP_RESET_CONTENT = 205,
    CWIST_HTTP_PARTIAL_CONTENT = 206,
    CWIST_HTTP_MULTI_STATUS = 207,
    CWIST_HTTP_ALREADY_REPORTED = 208,
    CWIST_HTTP_IM_USED = 226,
    /* 3xx Redirection */
    CWIST_HTTP_MULTIPLE_CHOICES = 300,
    CWIST_HTTP_MOVED_PERMANENTLY = 301,
    CWIST_HTTP_FOUND = 302,
    CWIST_HTTP_SEE_OTHER = 303,
    CWIST_HTTP_NOT_MODIFIED = 304,
    CWIST_HTTP_USE_PROXY = 305,
    CWIST_HTTP_TEMPORARY_REDIRECT = 307,
    CWIST_HTTP_PERMANENT_REDIRECT = 308,
    /* 4xx Client Error */
    CWIST_HTTP_BAD_REQUEST = 400,
    CWIST_HTTP_UNAUTHORIZED = 401,
    CWIST_HTTP_PAYMENT_REQUIRED = 402,
    CWIST_HTTP_FORBIDDEN = 403,
    CWIST_HTTP_NOT_FOUND = 404,
    CWIST_HTTP_METHOD_NOT_ALLOWED = 405,
    CWIST_HTTP_NOT_ACCEPTABLE = 406,
    CWIST_HTTP_PROXY_AUTHENTICATION_REQUIRED = 407,
    CWIST_HTTP_REQUEST_TIMEOUT = 408,
    CWIST_HTTP_CONFLICT = 409,
    CWIST_HTTP_GONE = 410,
    CWIST_HTTP_LENGTH_REQUIRED = 411,
    CWIST_HTTP_PRECONDITION_FAILED = 412,
    CWIST_HTTP_CONTENT_TOO_LARGE = 413,
    CWIST_HTTP_PAYLOAD_TOO_LARGE = 413,
    CWIST_HTTP_URI_TOO_LONG = 414,
    CWIST_HTTP_UNSUPPORTED_MEDIA_TYPE = 415,
    CWIST_HTTP_RANGE_NOT_SATISFIABLE = 416,
    CWIST_HTTP_EXPECTATION_FAILED = 417,
    CWIST_HTTP_IM_A_TEAPOT = 418,
    CWIST_HTTP_MISDIRECTED_REQUEST = 421,
    CWIST_HTTP_UNPROCESSABLE_CONTENT = 422,
    CWIST_HTTP_LOCKED = 423,
    CWIST_HTTP_FAILED_DEPENDENCY = 424,
    CWIST_HTTP_TOO_EARLY = 425,
    CWIST_HTTP_UPGRADE_REQUIRED = 426,
    CWIST_HTTP_PRECONDITION_REQUIRED = 428,
    CWIST_HTTP_TOO_MANY_REQUESTS = 429,
    CWIST_HTTP_REQUEST_HEADER_FIELDS_TOO_LARGE = 431,
    CWIST_HTTP_UNAVAILABLE_FOR_LEGAL_REASONS = 451,
    /* 5xx Server Error */
    CWIST_HTTP_INTERNAL_ERROR = 500,
    CWIST_HTTP_INTERNAL_SERVER_ERROR = 500,
    CWIST_HTTP_NOT_IMPLEMENTED = 501,
    CWIST_HTTP_BAD_GATEWAY = 502,
    CWIST_HTTP_SERVICE_UNAVAILABLE = 503,
    CWIST_HTTP_GATEWAY_TIMEOUT = 504,
    CWIST_HTTP_VERSION_NOT_SUPPORTED = 505,
    CWIST_HTTP_VARIANT_ALSO_NEGOTIATES = 506,
    CWIST_HTTP_INSUFFICIENT_STORAGE = 507,
    CWIST_HTTP_LOOP_DETECTED = 508,
    CWIST_HTTP_NOT_EXTENDED = 510,
    CWIST_HTTP_NETWORK_AUTHENTICATION_REQUIRED = 511
} cwist_http_status_t;

/**
 * @brief Return the standard reason phrase for an HTTP status code
 * (e.g. 404 -> "Not Found"). Unknown codes return NULL; applications may
 * also assign any int to a response status_code for non-standard codes.
 */
const char *cwist_http_status_reason(int status);

/** @brief Failure reason reported by the request receive APIs.
 * Distinguishes protocol errors (which deserve an error response before
 * close) from an orderly client disconnect (close quietly). */
typedef enum cwist_http_parse_error_t {
    CWIST_HTTP_PARSE_OK = 0,          /* No error. */
    CWIST_HTTP_PARSE_EOF,             /* Orderly close / no data: close quietly. */
    CWIST_HTTP_PARSE_MALFORMED,       /* 400: bad request-line, Host rules, CL/TE rules. */
    CWIST_HTTP_PARSE_HEADER_OVERFLOW, /* 431: header block exceeds the read buffer. */
    CWIST_HTTP_PARSE_BODY_TOO_LARGE,  /* 413: Content-Length exceeds the body cap. */
    CWIST_HTTP_PARSE_TE_UNSUPPORTED,  /* 501: unsupported transfer coding. */
    CWIST_HTTP_PARSE_EXPECT_FAILED,   /* 417: unsupported Expect value. */
    CWIST_HTTP_PARSE_VERSION_UNSUPPORTED, /* 505: HTTP major version other than 1. */
    CWIST_HTTP_PARSE_METHOD_NOT_IMPLEMENTED, /* 501: method longer than any implemented. */
    CWIST_HTTP_PARSE_URI_TOO_LONG           /* 414: request line exceeds the read buffer. */
} cwist_http_parse_error_t;

/** --- Constants and Limits --- */
#define CWIST_HTTP_MAX_HEADER_SIZE (8 * 1024)
#define CWIST_HTTP_MAX_BODY_SIZE (10 * 1024 * 1024)
#define CWIST_HTTP_STATUS_FORBIDS_BODY(status) \
    (((status) >= 100 && (status) < 200) || (status) == 204 || (status) == 205 || (status) == 304)
#define CWIST_HTTP_READ_BUFFER_SIZE (16 * 1024)
#define CWIST_HTTP_TIMEOUT_MS 30000
#define CWIST_HTTPS_HANDSHAKE_TIMEOUT_MS 45000  /* Total TLS handshake budget */
#define CWIST_HTTP_HEADERS_TIMEOUT_MS 120000 /* Total header read budget */
#define CWIST_HTTP_BODY_IDLE_TIMEOUT_MS 60000  /* Abort body read after this much silence */
#define CWIST_HTTP2_IDLE_TIMEOUT_MS 300000 /* Default h2 idle budget (env overridable) */
#define CWIST_HTTP_KEEP_ALIVE_TIMEOUT_SEC \
    15    /* Default keep-alive idle connection timeout in seconds */

/** --- Structures --- */

/** @brief Linked list node for request/response headers. */
typedef struct cwist_http_header_node {
    cwist_sstring *key;
    cwist_sstring *value;
    struct cwist_http_header_node *next;
    bool arena_owned;   ///< True when the node lives in a request arena (freed with the arena).
} cwist_http_header_node;

typedef struct cwist_http_request {
    cwist_http_method_t method;
    cwist_sstring *path;        ///< e.g., "/users/1"
    cwist_sstring *query;       ///< e.g., "active=true" (raw)
    cwist_query_map *query_params; ///< Parsed query parameters.
    cwist_query_map *path_params;  ///< Parsed path parameters (e.g. :id).
    cwist_sstring *version;     ///< e.g., "HTTP/1.1"
    cwist_http_header_node *headers;
    cwist_sstring *body;
    bool keep_alive;
    bool te_chunked_seen;  ///< Parser saw and validated Transfer-Encoding: chunked (HTTP/1.1).
    bool expect_100_seen;  ///< Parser saw and validated Expect: 100-continue (HTTP/1.1).
    int client_fd;
    struct cwist_app *app;  ///< Owning app context (if any).
    cwist_db *db;           ///< Shared database handle from cwist_app.
    bool upgraded;
    uint32_t stream_id;     ///< HTTP/2 or HTTP/3 stream ID (0 for HTTP/1.1).
    void *private_data;     ///< Internal framework use (protocol-specific context).
    void *route_middleware_state; ///< Router middleware chain state (internal).
    size_t content_length;
    cwist_endpoint_opt_t endpoint_opts; ///< Behavior hints for the active endpoint.
    cwist_query_map *flash; ///< Flash messages for this request (one-time read).
    void *session;          ///< cwist_session_t pointer set by session middleware.
    char *csrf_token;       ///< CSRF token populated by csrf middleware.
    void *arena;            ///< Per-request arena for bump-allocated structs (internal).
    void *async_conn;       ///< C1M connection shell when on the reactor path (internal).
    bool ws_async_handoff;  ///< WebSocket async path took fd ownership; C1M layer must detach.
    void *https_conn;       ///< HTTPS connection wrapper when on TLS path (internal).
    void *h2_queue;         ///< HTTP/2 async queue when on H2 path (internal).
    cwist_http_header_node *trailers; ///< Trailer fields kept separate from initial headers.
} cwist_http_request;

typedef void (*cwist_http_body_cleanup_fn)(const void *ptr, size_t len, void *ctx);

/**
 * @brief HTTP Response Object.
 * Supports standard string body or Zero-Copy pointer body.
 */
typedef struct cwist_http_response {
    cwist_sstring *version;     ///< e.g., "HTTP/1.1"
    cwist_http_status_t status_code;
    cwist_sstring *status_text; ///< e.g., "OK"
    cwist_http_header_node *headers;
    cwist_sstring *body;
    cwist_endpoint_opt_t endpoint_opts; ///< Mirrors req->endpoint_opts.

    /// Zero-Copy Pointer Body
    bool is_ptr_body;        ///< If true, body data is read from ptr_body
    const void *ptr_body;    ///< Pointer to external data (e.g., mmap region)
    size_t ptr_body_len;     ///< Length of external data
    cwist_http_body_cleanup_fn ptr_body_cleanup; ///< Optional release hook
    void *ptr_body_cleanup_ctx; ///< User data for release hook

    /// Fast File Streaming
    bool use_file_stream;        ///< True when sendfile/splice path is used.
    int file_stream_fd;          ///< Open descriptor for sendfile.
    size_t file_stream_len;      ///< Total bytes to stream.
    off_t file_stream_offset;    ///< Current offset for sendfile loop.
    bool file_stream_auto_close; ///< Close fd after streaming.

    /// Streaming producer (handlers generate the body chunk-by-chunk; issue
    /// #201 Phase 1). Chunked framing is appended to stream_buf at write
    /// time, so the memory and streaming boundaries emit identical bytes.
    bool stream_mode;          ///< cwist_http_response_stream_begin() ran.
    bool stream_ended;         ///< cwist_http_response_stream_end() ran.
    bool stream_failed;        ///< A live sink rejected a chunk/head.
    cwist_sstring *stream_buf; ///< Framed chunk payload (hex\r\ndata\r\n...).
    size_t stream_flushed;     ///< stream_buf prefix already pushed to stream_sink.
    int (*stream_sink)(void *ctx, const char *data, size_t len); ///< Live sink (streaming dispatch, HTTP/1 sockets).
    void *stream_sink_ctx;
    bool stream_head_sent;     ///< Head serialized and pushed to the sink.

    bool keep_alive;

    /// Alt-Svc header for HTTP/3 upgrade advertisement
    char *alt_svc;

    void *arena;            ///< Per-response arena for bump-allocated structs (internal).
    bool arena_borrowed;    ///< True when arena is shared (e.g. the request's) and must not be
                            ///< destroyed here.

    /// Deferred-response handoff (internal; see net/http/async.h)
    bool deferred;          ///< Handler deferred the response via cwist_async_defer (read-only).
    void *async;            ///< Owning cwist_async while deferred (read-only).
} cwist_http_response;

/** --- API Functions --- */

/** @name Request Lifecycle */
/** @{ */
cwist_http_request *cwist_http_request_create(void);
void cwist_http_request_destroy(cwist_http_request *req);
cwist_http_request *cwist_http_parse_request(const char *raw_request);
/**
 * @brief Parse an HTTP/1.x request held in a memory buffer (length-based;
 * the buffer may contain a binary body and need not be NUL-terminated).
 */
cwist_http_request *cwist_http_parse_request_len(const char *buf, size_t len);
/**
 * @brief Serialize a response into a freshly allocated HTTP/1.x buffer
 * (status line + headers + body).  Caller frees @p out with cwist_free().
 * File-streaming bodies require a socket unless the status forbids content;
 * no-content statuses serialize only their headers.
 * @return 0 on success, -1 on failure.
 */
int cwist_http_response_serialize(cwist_http_response *res, char **out, size_t *out_len);

/**
 * @name Streaming producer (chunked response bodies from handlers)
 *
 * A handler switches the response to chunked mode, writes the body
 * incrementally, and ends the stream. Under cwist_app_dispatch_stream() each
 * write is pushed to the host sink immediately (head first, lazily on the
 * first write), so SSE-style handlers deliver chunks while still running.
 * The cleartext HTTP/1 socket servers (classic and C1M) do the same with the
 * connection: the head goes out on the first write and each chunk as it is
 * written, so headers added after the first write are not sent. Over HTTPS
 * the framed bytes buffer until the handler returns. Under
 * cwist_app_dispatch_memory() the framed bytes buffer and serialize like
 * any other body. A body assigned before begin is discarded; writes
 * after end fail. When the handler returns without end, dispatch finalizes
 * the stream implicitly. Statuses that forbid content discard all chunks.
 */
/** @{ */
int cwist_http_response_stream_begin(cwist_http_response *res);
int cwist_http_response_stream_write(cwist_http_response *res, const char *data, size_t len);
int cwist_http_response_stream_end(cwist_http_response *res);
/** @} */
cwist_http_request *cwist_http_receive_request(int client_fd, char *read_buf, size_t buf_size,
                                               size_t *buf_len, cwist_http_parse_error_t *err_out);
/**
 * @brief Send a minimal HTTP/1.x error response (Connection: close) on a
 * socket, used to answer malformed requests before dropping them.
 * @param msg Plain-text body; NULL uses the status reason phrase.
 */
void cwist_http_send_error_response(int fd, int status, const char *msg);
/** @} */

/** @name Request Data Processing */
/** @{ */
cwist_sstring *cwist_get_client_ip_from_fd(int fd);

/**
 * @brief Resolve the request peer address for HTTP/1, HTTP/2, or HTTP/3.
 * @return Newly allocated textual IP, or NULL when the peer is unknown.
 *         IPv4-mapped IPv6 addresses are normalized to IPv4.
 */
cwist_sstring *cwist_http_request_client_ip(const cwist_http_request *req);

/**
 * @brief Format a time_t as an HTTP-date (RFC 7231).
 */
void cwist_http_format_date(time_t t, char *buf, size_t len);

/**
 * @brief Parse an HTTP-date string into a time_t.
 */
time_t cwist_http_parse_date(const char *str);
/** @} */

/** @name Response Lifecycle */
/** @{ */
cwist_http_response *cwist_http_response_create(void);
/**
 * @brief Create a response inside an existing (request) arena.
 * The response is bump-allocated from @p arena and shares its lifetime:
 * cwist_http_response_destroy releases body/header resources but leaves the
 * arena itself to the owner. @p arena must outlive the response.
 */
cwist_http_response *cwist_http_response_create_in_arena(void *arena);
void cwist_http_response_destroy(cwist_http_response *res);

/**
 * @brief Add a header using the response arena for its node and string storage.
 * Heap fallback and CR/LF rejection match cwist_http_header_add(). Prefer this
 * in allocation-sensitive handlers; key and value are copied.
 * @return INT16 0 on success, or an allocation/validation error.
 */
cwist_error_t cwist_http_response_header_add(cwist_http_response *res, const char *key,
                                             const char *value);

/**
 * @brief Sets a direct pointer for the response body (Zero Copy).
 * Use this when serving large files from memory mapped regions.
 * The pointer must remain valid until the response is sent.
 */
void cwist_http_response_set_body_ptr(cwist_http_response *res, const void *ptr, size_t len);
void cwist_http_response_set_body_ptr_managed(cwist_http_response *res, const void *ptr, size_t len,
                                              cwist_http_body_cleanup_fn cleanup, void *ctx);
void cwist_http_response_set_alt_svc(cwist_http_response *res, const char *alt_svc);

/**
 * @brief Build a string representation of an HTTP response.
 *
 * Supported API. Materializes the response status line, headers, and body
 * into a single contiguous string. Intended for debugging and logging; it
 * is not the wire-send path (see cwist_http_send_response()).
 *
 * @param res Response object to stringify. Must not be NULL.
 * @return Heap-allocated string of the full response, or NULL on invalid
 *         input or allocation failure. Caller owns the returned string.
 */
cwist_sstring *cwist_http_stringify_response(cwist_http_response *res);
cwist_error_t cwist_http_send_response(int client_fd, cwist_http_response *res);
/**
 * @brief Send only the status line and headers of a response (HEAD replies).
 * Content-Length still reflects the would-be body; body resources are
 * released without being transmitted.
 */
cwist_error_t cwist_http_send_response_head(int client_fd, cwist_http_response *res);
/**
 * @brief Whether the TCP_CORK coalescing layer is active for cleartext
 * HTTP/1.1 responses. Enabled at runtime with CWIST_USE_TCP_CORK=1 (burst
 * size via CWIST_TCP_CORK_BURST, default 256 KiB); always false off-Linux.
 */
bool cwist_tcp_cork_enabled(void);
/**
 * @brief Serialize only the status line and headers into a caller buffer.
 * Used by the TLS send path to stream header block and body separately.
 * @return Number of bytes written, or 0 when the complete block does not fit.
 */
size_t cwist_http_serialize_headers(cwist_http_response *res, char *buf, size_t buf_size);
cwist_error_t cwist_http_response_send_file(cwist_http_response *res, const char *file_path,
                                            const char *content_type_hint, size_t *out_size);
/** @} */

/** @name Header Manipulation */
/** @{ */
/**
 * @brief Prepend a header to the list.
 * @return INT16 0 on success; INT16 -1 when head is NULL or key/value contains
 *         CR or LF (nothing is added); a JSON error on allocation failure.
 *         Check with cwist_error_is_ok().
 */
cwist_error_t cwist_http_header_add(cwist_http_header_node **head, const char *key,
                                    const char *value);
/**
 * @brief Finds a header value by key.
 * @return Raw C-string pointer (NULL if not found).
 */
char *cwist_http_header_get(cwist_http_header_node *head, const char *key);
/**
 * @brief Remove all headers matching a name, honoring per-node ownership
 * (heap vs arena vs borrowed buffers).
 * @return Number of nodes removed.
 */
size_t cwist_http_header_remove(cwist_http_header_node **head, const char *key);
void cwist_http_header_free_all(cwist_http_header_node *head);

/**
 * @brief Add default security headers (CSP, X-Frame-Options, Permissions-Policy, etc.) if missing.
 *
 * Transport-agnostic: safe to call on HTTP and HTTPS responses.  HSTS is
 * intentionally excluded — use cwist_http_response_add_hsts() on TLS only.
 */
void cwist_http_response_add_security_headers(cwist_http_response *res);

/**
 * @brief Add Strict-Transport-Security to a TLS response (HTTPS only).
 *
 * RFC 6797 section 7.2 prohibits HSTS over plain HTTP.  Call this from HTTPS
 * handlers after cwist_http_response_add_security_headers(). No-op when
 * the header is already present.
 */
void cwist_http_response_add_hsts(cwist_http_response *res);
/** @} */

/** @name Request and response field accessors
 *
 * Read and write the commonly used request and response fields through
 * functions, so code outside C (language bindings in particular) can treat
 * cwist_http_request and cwist_http_response as opaque and does not depend
 * on their layout. Returned pointers are borrowed: they stay valid until the
 * field is changed or the request/response is destroyed. Strings are NUL
 * terminated; the length out-parameters (which may be NULL) also cover
 * bodies that contain NUL bytes.
 */
/** @{ */

/**
 * @brief Callback for cwist_http_request_foreach_header().
 * @param ctx The pointer passed to cwist_http_request_foreach_header().
 * @param name Header name as received.
 * @param name_len Length of @p name in bytes.
 * @param value Header value.
 * @param value_len Length of @p value in bytes.
 * @return 0 to continue, nonzero to stop the iteration.
 */
typedef int (*cwist_http_header_visit_fn)(void *ctx, const char *name, size_t name_len,
                                          const char *value, size_t value_len);

/** @brief Request method; CWIST_HTTP_UNKNOWN when @p req is NULL. */
cwist_http_method_t cwist_http_request_method(const cwist_http_request *req);

/**
 * @brief Request path without the query string (for example "/users/1").
 * @param req Request.
 * @param out_len Receives the length in bytes; may be NULL.
 * @return The path, or NULL (with *out_len 0) when @p req is NULL or has no path.
 */
const char *cwist_http_request_path(const cwist_http_request *req, size_t *out_len);

/**
 * @brief Raw query string without the leading '?' (for example "a=1&b=2").
 * @return The query, or NULL (with *out_len 0) when there is none.
 */
const char *cwist_http_request_query(const cwist_http_request *req, size_t *out_len);

/**
 * @brief Protocol version string (for example "HTTP/1.1").
 * @return The version, or NULL (with *out_len 0) when it is not set.
 */
const char *cwist_http_request_version(const cwist_http_request *req, size_t *out_len);

/**
 * @brief Request body bytes.
 * @return The body (NUL terminated, but it may contain NUL bytes; use
 *         @p out_len), or NULL (with *out_len 0) when @p req is NULL or has
 *         no body buffer. An empty body returns "" with length 0.
 */
const char *cwist_http_request_body(const cwist_http_request *req, size_t *out_len);

/**
 * @brief First request header named @p name, compared case-insensitively.
 * @return The value, or NULL when @p req or @p name is NULL or the header is absent.
 */
const char *cwist_http_request_header(const cwist_http_request *req, const char *name);

/**
 * @brief Visit every request header in list order.
 *
 * @p fn returning nonzero stops the iteration.
 * @return Number of headers visited (including the one that stopped it).
 */
size_t cwist_http_request_foreach_header(const cwist_http_request *req,
                                         cwist_http_header_visit_fn fn, void *ctx);

/**
 * @brief Decoded query parameter @p name.
 * @return The value, or NULL when absent.
 */
const char *cwist_http_request_query_param(const cwist_http_request *req, const char *name);

/**
 * @brief Path parameter @p name of a `:param` route (for "/users/:id", "id").
 * @return The value, or NULL when absent or outside a routed handler.
 */
const char *cwist_http_request_path_param(const cwist_http_request *req, const char *name);

/**
 * @brief The application that is serving @p req.
 *
 * Borrowed: the app owns itself and outlives every request it dispatches,
 * so the pointer is valid for as long as the request is. The caller must
 * not destroy it. Reading it is safe from the thread that handles the
 * request; what may be done with the app from there is what the app's own
 * functions allow while it is listening.
 *
 * @return The app, or NULL when @p req is NULL or was not dispatched by an
 *         app (one served by cwist_http_server_loop(), or built by hand).
 */
struct cwist_app *cwist_http_request_app(const cwist_http_request *req);

/**
 * @brief The app's shared database handle, as the request carries it.
 *
 * It is the handle cwist_app_get_db() returns for the request's app, copied
 * into the request when it is dispatched. Borrowed: the app owns the
 * handle, the caller must not close it, and it stays valid until the app
 * closes its database (cwist_app_destroy()). The handle is shared by every
 * request of the process, so a handler that uses it shares one connection
 * with the handlers running on other threads. A connection pool attached with
 * cwist_app_use_db_pool() is not reachable through the request; use
 * cwist_app_get_db_pool() with cwist_http_request_app().
 *
 * @return The handle, or NULL when @p req is NULL, was not dispatched by an
 *         app, or the app has no database (cwist_app_use_db() or
 *         cwist_app_use_nuke_db() was not called).
 */
cwist_db *cwist_http_request_db(const cwist_http_request *req);

/** @brief Response status code; 0 when @p res is NULL. */
cwist_http_status_t cwist_http_response_status(const cwist_http_response *res);

/** @brief Set the response status code. No-op when @p res is NULL. */
void cwist_http_response_set_status(cwist_http_response *res, cwist_http_status_t status);

/**
 * @brief Replace the response body with a copy of @p len bytes at @p data.
 *
 * Drops a zero-copy body set with cwist_http_response_set_body_ptr() (running
 * its cleanup hook) and a pending cwist_http_response_send_file() stream.
 * @param data Body bytes; may be NULL when @p len is 0.
 * @return 0 on success; -1 when @p res is NULL, @p data is NULL with a
 *         nonzero @p len, or memory ran out (the body is then unchanged).
 */
int cwist_http_response_set_body(cwist_http_response *res, const void *data, size_t len);

/**
 * @brief Current response body: the zero-copy body when one is set, the
 * buffered body otherwise. A file stream or producer stream is not included.
 * @return The body, or NULL (with *out_len 0) when @p res is NULL or no body
 *         buffer exists.
 */
const void *cwist_http_response_body(const cwist_http_response *res, size_t *out_len);

/**
 * @brief First response header named @p name, compared case-insensitively.
 * @return The value, or NULL when absent.
 */
const char *cwist_http_response_header(const cwist_http_response *res, const char *name);
/** @} */

/** @name Helpers */
/** @{ */
const char *cwist_http_method_to_string(cwist_http_method_t method);
cwist_http_method_t cwist_http_string_to_method(const char *method_str);
cwist_http_method_t cwist_http_string_to_method_len(const char *str, size_t len);
/** @} */

/** @name TCP Socket Helpers */
/** @{ */
/** @brief Create an IPv4 socket and perform bind/listen. */
int cwist_make_socket_ipv4(struct sockaddr_in *sockv4, const char *address, uint16_t port,
                           uint16_t backlog);
/** @brief Create a dual-stack IPv6 socket and perform bind/listen. */
int cwist_make_socket_dual(struct sockaddr_in6 *sockv6, const char *address, uint16_t port,
                           uint16_t backlog);
/** @brief Accept sockets and invoke a handler callback. */
cwist_error_t cwist_accept_socket(int server_fd, struct sockaddr *sockv4,
                                  void (*handler_func)(int client_fd, void *ctx), void *ctx);
/** @} */

typedef struct cwist_server_config {
    bool use_forking;     ///< Process per request.
    bool use_threading;   ///< Thread per request.
    bool use_epoll;       ///< Use epoll for accepting.
} cwist_server_config;

cwist_error_t cwist_http_server_loop(int server_fd, cwist_server_config *config,
                                     void (*handler)(int, void *), void *ctx);
int headers_have_content_length(cwist_http_header_node *headers);

/** @brief Initialize the handler pool in the mode CWIST_C1M_MODE selects. */
int cwist_http_pool_init(void);
/** @brief Initialize the handler pool as reactor workers (@p use_c1m) or the
 *  classic thread pool, without reading CWIST_C1M_MODE. */
int cwist_http_pool_init_mode(bool use_c1m);
void cwist_http_pool_limit_core(unsigned int limit);
void cwist_http_pool_submit(int client_fd, void (*handler)(int, void *), void *ctx);
bool cwist_http_pool_rearm_current(int client_fd, void (*handler)(int, void *), void *ctx);
void cwist_http_pool_destroy(void);

/* --- Event-driven (one-shot) connection path for the C1M reactor ---------
 * The classic pool handler parks a worker thread on each keep-alive
 * connection, capping concurrent connections at the thread count.  The async
 * path below never blocks on a read: the callback drains whatever arrived,
 * serves every complete request, and rearms the fd, so one thread can hold
 * hundreds of thousands of mostly-idle connections.
 *
 * Writes on the deferred-completion path are resumable: when a slow client
 * saturates the socket, cwist_http_async_send_response deep-copies the unsent
 * remainder and parks it on a one-shot POLLOUT slot instead of blocking the
 * reactor thread in a poll() wait.  Synchronous (non-deferred) responses
 * still use the bounded poll wait inside cwist_http_send_response
 * (CWIST_HTTP_TIMEOUT_MS). */
typedef enum {
    CWIST_ASYNC_CLOSE = 0,  /* Close fd and release the connection. */
    CWIST_ASYNC_REARM,      /* Keep the connection; wait for more reads. */
    CWIST_ASYNC_DETACH,     /* Handler took ownership of fd (h2c, upgrades). */
    CWIST_ASYNC_DEFER,      /* Completion/continuation owns fd and conn; leave untouched. */
    /* Like DETACH, but the inflight slot stays counted: the handler must call
     * cwist_http_inflight_release() once it has closed the fd (h2c handoff
     * threads, which must stay inside the inflight cap while they run). */
    CWIST_ASYNC_DETACH_HELD
} cwist_async_action_t;

typedef cwist_async_action_t (*cwist_async_handler_t)(int fd, struct cwist_http_async_conn *conn);

typedef struct cwist_http_async_conn {
    int fd;
    void *user_ctx;                       /* Owning app context. */
    char *rbuf;                           /* Lazy recv stash; freed while empty. */
    size_t cap;
    size_t len;
    char *obuf; /* Coalesced output stash (C1M async batch); reused across turns. */
    size_t ocap;
    size_t olen;
    bool virgin; /* No bytes seen yet (h2c preface sniff). */
    bool expect_continue_sent; /* 100 Continue already emitted for the pending request. */
    uint32_t last_active_sec; /* Monotonic timestamp of last activity (for idle reaping). */
    uint32_t worker_id; /* Assigned worker thread index for load tracking. */
    cwist_reactor_t *reactor; /* Owning reactor (deferred-response completion target). */
    cwist_async_handler_t handler; /* Connection handler, reused for re-arm after a defer. */
    bool peer_eof; /* Read side closed; drain complete buffered requests. */
    /* RX receive path (Linux reactors only: a RECV SQE on an io_uring ring,
     * or the reactor's own recv() on an epoll one; unused elsewhere).
     * Wait-state discipline, all transitions on the
     * reactor owner thread: at most one of {RECV SQE in flight, one-shot
     * POLL armed} at any time, or NONE while buffered work is served.
     * While rx_recv_inflight is true the stash buffer must not move or be
     * consumed: the in-flight SQE references rbuf + len. */
    bool rx_recv_inflight; /* RECV SQE armed on the reactor ring. */
    bool rx_data_ready;    /* RECV completion already staged bytes into the stash. */
    /* Learned mode: set when an armed RECV completed -EAGAIN (the client
     * sends one request per idle period, so arming RECV first just burns an
     * SQE before the POLL fallback).  Cleared whenever a RECV stages bytes,
     * so pipelining clients keep the SQE path.  While set, waits go straight
     * to the legacy POLL, making the steady-state op count identical to the
     * legacy path for non-pipelining clients. */
    bool rx_prefers_poll;
    uint64_t rx_armed_ns;  /* Latency-probe arm timestamp of the in-flight RECV. */
    /* Env-gated kernel-arrival probe (CWIST_KERN_TS=1, Linux only, experiment
     * instrumentation for issue #153): monotonic time of the recvmsg that
     * last delivered request bytes. Paired with SCM_TIMESTAMPNS at fill time. */
    uint64_t kern_last_mono_ns;
    bool kern_valid;
    /* Last BDR hit on this connection: repeated routes skip the SipHash and
     * bucket walk via a content-compare (validated under the EBR epoch on
     * every use). Zero-initialized at connection setup. */
    cwist_bdr_cursor_t bdr_cursor;
    /* Hysteresis anchor for the idle stash shrink (CWIST_ASYNC_STASH_IDLE_SEC):
     * monotonic time the rbuf/obuf capacity was last grown. While requests
     * keep needing capacity the stash is never shrunk at re-arm; one idle
     * window after the last growth it converges to the small floor. */
    uint32_t stash_grown_sec;
    /* Idle keep-alive sweep (src/net/http/http.c). A connection that waits
     * for its next request without sending anything never fires a reactor
     * event, so the per-worker sweep timer finds it through this list and
     * wakes it with shutdown(); the normal event path then closes it.
     * reap_state: 0 = not tracked, 1 = on the worker's incoming handoff stack,
     * 2 = on the owner-thread list. All but reap_dead are owner-thread only
     * once the connection reaches state 2. */
    struct cwist_http_async_conn *reap_prev;
    struct cwist_http_async_conn *reap_next;
    struct cwist_http_async_conn *reap_in_next;
    uint8_t reap_state;
    bool reap_waiting; /* An armed wait (POLL, RECV, or a parked POLLOUT write):
                        * no handler or defer in progress, so the idle sweep
                        * may kick it past its deadline. */
    bool reap_kicked;  /* shutdown() already issued by the sweep. */
    bool reap_dead;    /* Initial arm failed; the owner sweep releases the shell. */
    void *https_conn; /* Established TLS transport; NULL for cleartext. */
    uint8_t tls_wait; /* 0 = read readiness, 1 = write readiness. */
} cwist_http_async_conn_t;

/* Re-arm a connection after a deferred response completed on the reactor
 * thread (keep-alive), reusing the same one-shot event slot model as
 * http_async_event_cb. Buffered bytes resume through a posted continuation,
 * not recursively inline. On failure the fd is closed and conn released. */
bool cwist_http_async_rearm(int client_fd, cwist_reactor_t *reactor, cwist_http_async_conn_t *conn);
/* Pipelined continuations dropped (and their connections closed) because the
 * reactor post queue was full. Monotonic; useful for shed-rate alerting. */
long cwist_http_continuation_shed_count(void);
/* Live C1M connections (accepted, not yet released). Shutdown drain polls
 * this for an early exit; also useful for metrics. */
long cwist_http_inflight_count(void);
/* Drop one inflight slot held by a CWIST_ASYNC_DETACH_HELD handler (h2c
 * handoff thread) once its connection is closed. */
void cwist_http_inflight_release(void);

/* Send a deferred completion's response on the reactor path without ever
 * blocking the reactor thread: speculative non-blocking write first; on a
 * partial write the unsent remainder is deep-copied into an owned buffer and
 * parked on a one-shot POLLOUT slot, which resumes the send and then re-arms
 * (keep_alive) or closes exactly like the synchronous completion.  File-stream
 * bodies keep the existing bounded-blocking send path.  Takes over rearm/close
 * of (client_fd, conn) in all outcomes. */
void cwist_http_async_send_response(int client_fd, cwist_http_response *res,
                                    cwist_reactor_t *reactor, cwist_http_async_conn_t *conn,
                                    bool keep_alive, bool head_only);

typedef enum {
    CWIST_ASYNC_SEND_KEEPALIVE = 0,
    CWIST_ASYNC_SEND_CLOSE,
    CWIST_ASYNC_SEND_DEFERRED
} cwist_async_send_status_t;

cwist_async_send_status_t cwist_http_send_response_async(int client_fd, cwist_http_response *res,
                                                         cwist_http_async_conn_t *conn,
                                                         bool keep_alive, bool head_only);

/* Response write coalescing on the cleartext C1M async batch path: responses
 * served within one reactor turn accumulate in conn->obuf (capped at
 * CWIST_HTTP_COALESCE_MAX bytes) and flush with a single speculative write
 * at the yield/rearm point; a partial flush hands the remainder to the
 * parked-write mechanism.  cwist_http_coalesce_flush_blocking drains the
 * stash through the bounded poll wait and is reserved for ordering-critical
 * points (deferred completions, file streams, 100 Continue, cap overflow).
 * cwist_http_send_response_coalesced mirrors cwist_http_send_response_async
 * but appends to the stash instead of writing to the fd. */
#define CWIST_HTTP_COALESCE_MAX (256 * 1024)

typedef enum {
    CWIST_COALESCE_FLUSH_DONE = 0, /* Stash fully written (or empty). */
    CWIST_COALESCE_FLUSH_PARKED, /* Remainder parked on POLLOUT; slot owns fd/conn. */
    CWIST_COALESCE_FLUSH_ERROR /* Fatal; caller closes. */
} cwist_coalesce_flush_status_t;

int cwist_http_coalesce_append(cwist_http_async_conn_t *conn, const void *data, size_t len);
cwist_coalesce_flush_status_t
cwist_http_coalesce_flush(int client_fd, cwist_http_async_conn_t *conn, bool keep_alive);
int cwist_http_coalesce_flush_blocking(int client_fd, cwist_http_async_conn_t *conn);
int cwist_http_coalesce_error_response(cwist_http_async_conn_t *conn, int status);
cwist_async_send_status_t cwist_http_send_response_coalesced(int client_fd,
                                                             cwist_http_response *res,
                                                             cwist_http_async_conn_t *conn,
                                                             bool keep_alive, bool head_only);

typedef enum {
    CWIST_RECV_OK = 0,
    CWIST_RECV_NEED_MORE, /* Partial request; rearm and wait. */
    CWIST_RECV_FATAL /* Protocol error / overflow; close. */
} cwist_recv_status_t;

bool cwist_http_pool_submit_async(int client_fd, cwist_async_handler_t handler, void *ctx);
/* Returns 0 on data/EAGAIN/EOF, -1 on fatal error. EOF sets peer_eof;
 * drain complete buffered requests, then close instead of waiting for input. */
int cwist_http_async_conn_fill(cwist_http_async_conn_t *conn);
cwist_recv_status_t cwist_http_receive_request_nb(cwist_http_async_conn_t *conn,
                                                  cwist_http_request **out,
                                                  cwist_http_parse_error_t *err_out);

extern const int CWIST_CREATE_SOCKET_FAILED;
extern const int CWIST_HTTP_UNAVAILABLE_ADDRESS;
extern const int CWIST_HTTP_BIND_FAILED;
extern const int CWIST_HTTP_SETSOCKOPT_FAILED;
extern const int CWIST_HTTP_LISTEN_FAILED;

#endif
