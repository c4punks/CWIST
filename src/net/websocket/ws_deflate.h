/**
 * @file ws_deflate.h
 * @brief Internal RFC 7692 permessage-deflate support for CWIST WebSockets.
 *
 * Not part of the public v4 API. The negotiation is decided once from the
 * upgrade request; the per-connection zlib codec lives in a side table keyed
 * by the (frozen-layout) cwist_websocket pointer, or in the opaque async
 * connection struct.
 */

#ifndef __CWIST_WS_DEFLATE_H__
#define __CWIST_WS_DEFLATE_H__

#include <cwist/net/websocket/websocket.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct ws_deflate ws_deflate;

typedef struct {
    bool enabled;
    bool server_no_context_takeover;
    bool client_no_context_takeover;
    int server_window_bits; /* raw deflate window, 9..15 */
    int client_window_bits; /* raw inflate window, 8..15 */
    /* Value for the Sec-WebSocket-Extensions response header (NUL-terminated). */
    char response[160];
} ws_deflate_negotiation;

/** Decide permessage-deflate from the request's Sec-WebSocket-Extensions. */
void ws_deflate_negotiate_request(const cwist_http_request *req, ws_deflate_negotiation *out);

/** Remember the decision for @p fd so the connection-creation path can pick
 *  it up, replacing any earlier one for @p fd. Returns false when it could not
 *  be stored (bad fd, table full); the caller must then not advertise the
 *  extension. */
bool ws_deflate_pending_set(int fd, const ws_deflate_negotiation *neg);
/** Take (and clear) the decision for @p fd. Returns false when none was set. */
bool ws_deflate_pending_take(int fd, ws_deflate_negotiation *out);
/** Drop any pending decision for @p fd (handshake rejected). */
void ws_deflate_pending_clear(int fd);
/** Number of stored decisions (tests). */
size_t ws_deflate_pending_count(void);

/** Allocate the per-connection codec for an accepted negotiation, or NULL. */
ws_deflate *ws_deflate_create(const ws_deflate_negotiation *neg);
void ws_deflate_destroy(ws_deflate *d);

/** Bind/get/unbind the codec for a blocking cwist_websocket. */
bool ws_deflate_bind(const cwist_websocket *ws, ws_deflate *d);
ws_deflate *ws_deflate_get(const cwist_websocket *ws);
void ws_deflate_unbind(const cwist_websocket *ws);

/** Track whether the fragmented message being reassembled was compressed. */
bool ws_deflate_frag_compressed(const ws_deflate *d);
void ws_deflate_set_frag_compressed(ws_deflate *d, bool v);

/**
 * @brief Compress one whole data message (RFC 7692 section 7.2.1), or decide
 * to send it uncompressed.
 *
 * Messages shorter than ws_deflate_min_bytes(), and messages DEFLATE does not
 * make smaller, are sent as they are with RSV1 clear (RFC 7692 section 6
 * lets an endpoint choose per message). The trailing 0x00 0x00 0xff 0xff sync
 * flush marker is removed, as the extension requires. The zlib stream is
 * borrowed from a shared pool for this call only (no context takeover).
 *
 * @return 1 with a cwist_alloc()'d buffer in @p out_buf (NUL-terminated past
 *         @p out_len) when the message is to be sent compressed; 0 to send the
 *         original bytes uncompressed; -1 on allocation or codec failure.
 */
int ws_deflate_compress_message(ws_deflate *d, const uint8_t *data, size_t len, uint8_t **out_buf,
                                size_t *out_len);

/** False when CWIST_WS_DEFLATE turns permessage-deflate off process-wide. */
bool ws_deflate_globally_enabled(void);

/** Smallest message compressed: CWIST_WS_DEFLATE_MIN_BYTES, default 128. */
size_t ws_deflate_min_bytes(void);

/** Number of pooled zlib streams currently allocated (tests). */
size_t ws_deflate_pool_streams(void);

/**
 * @brief Decompress one whole data message (RFC 7692 section 7.2.2).
 *
 * Output is bounded by the smaller of @p max_out and
 * ws_deflate_max_inflated_bytes() (0 for @p max_out means the latter alone).
 *
 * @param too_big Optional; set to true when NULL is returned because the
 *        message would exceed the bound (answer with close code 1009).
 * @return cwist_alloc()'d buffer, or NULL on invalid DEFLATE data, incomplete
 *         input, allocation failure, or when the message would exceed the cap.
 */
uint8_t *ws_deflate_decompress(ws_deflate *d, const uint8_t *data, size_t len, size_t max_out,
                               size_t *out_len, bool *too_big);

/** Cap on one inflated message: CWIST_WS_MAX_INFLATED_BYTES, default 4 MiB. */
size_t ws_deflate_max_inflated_bytes(void);

#endif
