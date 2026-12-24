/**
 * @file multipart.h
 * @brief RFC 7578 multipart/form-data parser.
 */

#ifndef __CWIST_MULTIPART_H__
#define __CWIST_MULTIPART_H__

#include <stddef.h>

typedef struct cwist_multipart_field {
    char *name;           ///< Form field name.
    char *filename;       ///< File name (NULL for non-file fields).
    char *content_type;   ///< Content-Type of the part (NULL if absent).
    char *data;           ///< Raw part body (may contain binary data); NUL-terminated after @p data_len bytes.
    size_t data_len;      ///< Length of @p data in bytes.
    struct cwist_multipart_field *next;
} cwist_multipart_field;

typedef struct cwist_multipart_result {
    cwist_multipart_field *fields; ///< Head of the field linked list.
} cwist_multipart_result;

/**
 * @brief Parse a multipart/form-data body.
 *
 * @param body       Raw body buffer (may contain binary data).
 * @param body_len   Length of @p body in bytes.
 * Text before the first delimiter (the preamble) and spaces or tabs at the
 * end of a delimiter line are ignored (RFC 2046 section 5.1.1).
 *
 * @param boundary   Boundary string (without leading hyphens).
 * @return Parsed result, or NULL on allocation failure or malformed input.
 */
cwist_multipart_result *cwist_multipart_parse(const char *body, size_t body_len,
                                              const char *boundary);

/**
 * @brief Free all memory associated with a multipart parse result.
 * @param result Result to destroy. NULL is ignored.
 */
void cwist_multipart_result_destroy(cwist_multipart_result *result);

/**
 * @brief Extract the boundary string from a Content-Type header value.
 *
 * @param content_type Content-Type header value, e.g.
 *        "multipart/form-data; boundary=----WebKitFormBoundary..."
 * @return Heap-allocated boundary string (caller must free), or NULL if not found.
 */
char *cwist_multipart_extract_boundary(const char *content_type);

/**
 * @brief Default maximum total header bytes allowed per part in the streaming parser (16 KiB).
 */
#define CWIST_MULTIPART_STREAM_DEFAULT_MAX_HEADERS 16384u

/**
 * @brief Default maximum number of parts allowed in the streaming parser.
 */
#define CWIST_MULTIPART_STREAM_DEFAULT_MAX_PARTS 1024u

/**
 * @brief Metadata for a single part delivered to on_part_begin().
 *
 * All strings are NUL-terminated and valid for the duration of the
 * on_part_begin() callback; callers needing them afterward must copy them.
 */
typedef struct cwist_multipart_part_meta {
    const char *name;         ///< Form field name (always non-NULL).
    const char *filename;     ///< File name (RFC 5987 decoded if filename* present), or NULL.
    const char *content_type; ///< Part Content-Type header value, or NULL if absent.
} cwist_multipart_part_meta_t;

/**
 * @brief Callback table for the incremental streaming multipart/form-data parser.
 *
 * Returning a non-zero value from any callback immediately aborts parsing and
 * causes cwist_multipart_stream_feed() to return -1. Any callback may be NULL.
 *
 * on_part_data() receives a part body in one or more pieces. Its @p data is not
 * NUL-terminated and is valid only for the duration of the callback: it may
 * point into the chunk passed to cwist_multipart_stream_feed() or into
 * temporary storage of the parser. Callers needing the bytes afterward must
 * copy them.
 */
typedef struct cwist_multipart_stream_callbacks {
    int (*on_part_begin)(const cwist_multipart_part_meta_t *meta, void *user_ctx);
    int (*on_part_data)(const char *data, size_t len, void *user_ctx);
    int (*on_part_end)(void *user_ctx);
} cwist_multipart_stream_callbacks_t;

/**
 * @brief Opaque handle for an incremental streaming multipart/form-data parser.
 */
typedef struct cwist_multipart_stream cwist_multipart_stream_t;

/**
 * @brief Create a streaming multipart/form-data parser.
 *
 * Extracts and validates the boundary parameter from @p content_type without
 * buffering the upload body in memory.
 *
 * @param content_type           HTTP Content-Type header value (e.g.
 *                               "multipart/form-data; boundary=...").
 * @param cbs                    Callback table (copied internally; may be NULL).
 * @param user_ctx               Opaque pointer forwarded to every callback.
 * @param max_part_headers_bytes Maximum total header bytes per part
 *                               (0 uses CWIST_MULTIPART_STREAM_DEFAULT_MAX_HEADERS).
 * @param max_parts              Maximum number of parts in the stream
 *                               (0 uses CWIST_MULTIPART_STREAM_DEFAULT_MAX_PARTS).
 * @return Newly allocated stream parser, or NULL on invalid Content-Type or allocation failure.
 */
cwist_multipart_stream_t *cwist_multipart_stream_create(
    const char *content_type,
    const cwist_multipart_stream_callbacks_t *cbs,
    void *user_ctx,
    size_t max_part_headers_bytes,
    size_t max_parts);

/**
 * @brief Feed a chunk of raw request body bytes into the streaming parser.
 *
 * Safe across arbitrary chunk boundaries (including 1-byte chunks, split
 * boundaries/headers, and binary payloads containing NUL bytes).
 *
 * @param s     Stream parser handle.
 * @param chunk Pointer to chunk bytes (may be NULL only when @p len == 0).
 * @param len   Number of bytes in @p chunk.
 * @return 0 on success, -1 on parse error, limit exceeded, or callback abort.
 */
int cwist_multipart_stream_feed(cwist_multipart_stream_t *s, const char *chunk, size_t len);

/**
 * @brief Finalize the streaming parser after all body bytes have been fed.
 *
 * Verifies that the closing delimiter ("--boundary--") was reached cleanly.
 *
 * @param s Stream parser handle.
 * @return 0 if the stream reached its closing delimiter without error, -1 otherwise.
 */
int cwist_multipart_stream_finish(cwist_multipart_stream_t *s);

/**
 * @brief Destroy a streaming multipart parser and release all owned memory.
 *
 * Safe to call with NULL.
 *
 * @param s Stream parser handle.
 */
void cwist_multipart_stream_destroy(cwist_multipart_stream_t *s);

#endif
