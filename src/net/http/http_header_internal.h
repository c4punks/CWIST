/**
 * @file http_header_internal.h
 * @brief Private header-list helpers shared between http.c and the app layer.
 */

#ifndef CWIST_NET_HTTP_HEADER_INTERNAL_H
#define CWIST_NET_HTTP_HEADER_INTERNAL_H

#include <cwist/net/http/http.h>

/**
 * @brief Prepend a response header whose key and value are borrowed, not copied.
 *
 * The node and its string structs come from the response arena (heap when the
 * response has none); the characters are referenced in place. Use it only for
 * strings that stay unchanged until the response is destroyed: literals, or
 * data owned by the app such as immutable asset metadata. Key and value are
 * validated like cwist_http_response_header_add(), so CR, LF and NUL are
 * still rejected.
 *
 * @param res Response to extend.
 * @param key Header name; must outlive the response.
 * @param value Header value; must outlive the response and not be modified.
 * @return Tagged CWIST error: success, -1 for invalid input, or an
 *         allocation failure.
 */
cwist_error_t cwist_http_response_header_add_borrowed(cwist_http_response *res, const char *key,
                                                      const char *value);

/**
 * @brief Add one "cookie" field of an HTTP/2 or HTTP/3 request.
 *
 * Those protocols may split the Cookie header into one field per
 * cookie-pair (RFC 9113 section 8.2.3, RFC 9114 section 4.2.1). Before the
 * request reaches the application they MUST be joined into one value with
 * "; ", so this appends to an existing "cookie" header instead of adding a
 * second one.
 *
 * @param head Request header list.
 * @param value Value of the cookie field.
 * @return Tagged CWIST error: success, -1 for invalid input, or an
 *         allocation failure.
 */
cwist_error_t cwist_http_header_add_cookie_field(cwist_http_header_node **head, const char *value);

/**
 * @brief Store a validated HTTP/2 or HTTP/3 pseudo-header (e.g. ":protocol")
 *        on a request's header list so handlers/hooks can inspect it via
 *        cwist_http_request_header() / cwist_http_header_get().
 */
cwist_error_t cwist_http_header_add_pseudo(cwist_http_header_node **head, const char *key,
                                           const char *value);

/**
 * @brief Serialize a response header block of any size (#1585).
 *
 * Writes into @p buf when the block fits; otherwise builds it in a heap
 * buffer returned through @p heap_out (the caller frees it with cwist_free)
 * and returns its length. A block larger than 256 KiB, or one that cannot
 * be serialized at all, is replaced by a 500 header block with
 * Connection: close written into @p buf, framed for the body the response
 * still carries.
 *
 * @return Header length; the bytes are at *heap_out when it is non-NULL,
 *         else at @p buf. 0 only when even the 500 block does not fit.
 */
size_t cwist_http_serialize_headers_alloc(cwist_http_response *res, char *buf, size_t buf_size,
                                          char **heap_out);

/**
 * @brief Validate a Host / :authority value per RFC 9110 (rejects empty and userinfo).
 */
bool cwist_http_host_is_valid(const char *host, size_t len);

/**
 * @brief Blocking read callback for cwist_http_read_chunked_body_with().
 * @return > 0 bytes read, 0 on EOF/timeout, < 0 on fatal error.
 */
typedef ssize_t (*cwist_http_chunk_read_fn)(void *ctx, char *dst, size_t cap, int timeout_ms);

/**
 * @brief Read and decode a Transfer-Encoding: chunked body using @p read_fn.
 */
int cwist_http_read_chunked_body_with(cwist_http_chunk_read_fn read_fn, void *ctx, char *buf,
                                      size_t *avail, size_t buf_cap, cwist_sstring *out);

/**
 * @brief Parse one request header block whose end the caller already found.
 *
 * @param buf Start of the buffer; empty lines before the request-line are
 *        skipped (RFC 9112 section 2.2).
 * @param header_len Bytes of @p buf through the terminating CRLFCRLF. Bytes
 *        after it (body or pipelined requests) are not passed in and never
 *        become part of req->body.
 * @param header_end Pointer to the terminating CRLFCRLF inside @p buf.
 * @param err_out Optional; set to the parse failure on NULL return.
 */
cwist_http_request *cwist_http_parse_request_block(const char *buf, size_t header_len,
                                                   const char *header_end,
                                                   cwist_http_parse_error_t *err_out);

/**
 * @brief Body bytes to write after the head: the unsent part of a producer
 *        stream's framed stream_buf, else the pointer body, else body.
 */
void cwist_http_response_body_view(const cwist_http_response *res, const void **ptr,
                                   size_t *len);

/**
 * @brief Append the terminating chunk to a producer stream the handler did
 *        not end, so a socket or TLS send path can write it as one buffered
 *        chunked body (#1552). Turns keep-alive off when that fails.
 * @return false when the terminator could not be appended.
 */
bool cwist_http_response_stream_finalize(cwist_http_response *res);

/**
 * @brief Whether a request head that has not been fully received already
 *        starts with a method longer than any CWIST implements.
 *
 * Leading empty lines are skipped (RFC 9112 section 2.2). True when the
 * first HTTP_MAX_METHOD_LEN + 1 octets of the request-line are all tchar:
 * no implemented method fits, so RFC 9112 section 3 has the server answer
 * 501 instead of reading on until the header limit (431).
 */
bool cwist_http_method_overlong(const char *buf, size_t len);

/**
 * @brief Which error a request head over the read-buffer limit gets.
 *
 * RFC 9112 section 3: when the request line itself has no end within the
 * first @p limit octets (after leading empty lines), the request-target is
 * too long and the answer is 414; otherwise the header fields are, and the
 * answer is 431 (#1674).
 */
cwist_http_parse_error_t cwist_http_overflow_error(const char *buf, size_t len, size_t limit);

/**
 * @brief Whether an HTTP/1.1 request with Expect: 100-continue is owed an
 *        interim 100 now.
 *
 * True while content is still held back (RFC 9110 section 10.1.1), and
 * whenever the request also carries Upgrade, since RFC 9110 section 7.8
 * requires the 100 before any 101.
 *
 * @param req Parsed request head.
 * @param body_received Content octets already buffered after the head.
 */
bool cwist_http_expect_continue_due(const cwist_http_request *req, size_t body_received);

#endif
