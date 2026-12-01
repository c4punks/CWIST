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

#endif
