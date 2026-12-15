/**
 * @file websocket.h
 * @brief WebSocket upgrade and frame handling.
 */

#ifndef __CWIST_WEBSOCKET_H__
#define __CWIST_WEBSOCKET_H__

#include <cwist/net/http/http.h>
#include <stdint.h>
#include <stdbool.h>

typedef enum {
    CWIST_WS_FRAME_CONTINUATION = 0x0,
    CWIST_WS_FRAME_TEXT = 0x1,
    CWIST_WS_FRAME_BINARY = 0x2,
    CWIST_WS_FRAME_CLOSE = 0x8,
    CWIST_WS_FRAME_PING = 0x9,
    CWIST_WS_FRAME_PONG = 0xA
} cwist_ws_opcode_t;

typedef struct cwist_websocket {
    int fd;
    bool is_closed;
    /* Fragmented-message reassembly state (RFC 6455 section 5.4).
     * frag_buf accumulates payload bytes across FIN=0 frames. frag_opcode is
     * CONTINUATION while idle, or the first fragment's opcode while active. */
    uint8_t *frag_buf;
    size_t frag_len;
    size_t frag_cap;
    cwist_ws_opcode_t frag_opcode;
} cwist_websocket;

typedef struct cwist_ws_frame {
    bool fin;
    cwist_ws_opcode_t opcode;
    uint8_t *payload;
    size_t payload_len;
} cwist_ws_frame;

/**
 * @brief Validate the upgrade request and fill a 101 Switching Protocols response.
 *
 * Computes the Sec-WebSocket-Accept key (sha1 + base64), sets status 101 and
 * the Upgrade/Connection/Sec-WebSocket-Accept headers on @p res, but does NOT
 * send anything. A version mismatch fills a 426 response instead.
 *
 * The Origin check is the default one described at
 * cwist_websocket_upgrade_response_ex() with a NULL list.
 *
 * @param req Parsed upgrade request to validate.
 * @param res Response object to fill (must be empty).
 * @return true when the handshake is valid and @p res carries the 101 reply.
 */
bool cwist_websocket_upgrade_response(cwist_http_request *req, cwist_http_response *res);

/**
 * @brief Validate an upgrade with an Origin allow-list (RFC 6455 section 10.2).
 *
 * Entries are exact origins ("https://app.example.com"), "same-origin"
 * (the Origin's scheme is the request's own, https on a TLS connection and
 * http otherwise, and its host and port equal the request's Host, with the
 * scheme's default port when omitted), or "*" (any
 * Origin, and a request without one). A list without "*" rejects a request
 * that has no Origin; a rejected request gets 403.
 *
 * With a NULL list, CWIST_WS_ALLOWED_ORIGINS (the same entries,
 * comma-separated) applies when it is set. When it is not set, a request
 * with an Origin must be same-origin and a request without Origin is
 * accepted: browsers always send Origin, and clients that do not (CLI
 * tools, servers) attach no browser cookies on a foreign page's behalf.
 * X-Forwarded-Proto and Forwarded are not trusted, so behind a
 * TLS-terminating proxy the page's https origin must be listed.
 *
 * @param allowed_origins Allowed origins, or NULL for the default above.
 * @param origin_count Number of entries. A non-NULL empty list rejects every request.
 */
bool cwist_websocket_upgrade_response_ex(cwist_http_request *req, cwist_http_response *res,
                                         const char *const *allowed_origins, size_t origin_count);

/**
 * @brief Upgrade a standard HTTP request to a WebSocket connection.
 *
 * Applies the default Origin check (see cwist_websocket_upgrade_response_ex()
 * with a NULL list) and sends 403 or 426 when the request is refused.
 *
 * @return `NULL` if the handshake fails or the request is invalid, otherwise the upgraded context.
 */
cwist_websocket *cwist_websocket_upgrade(cwist_http_request *req, int client_fd);

/**
 * @brief Upgrade with an exact Origin allowlist and send 403/426 failures when applicable.
 */
cwist_websocket *cwist_websocket_upgrade_ex(cwist_http_request *req, int client_fd,
                                            const char *const *allowed_origins,
                                            size_t origin_count);

/**
 * @brief The upgrade request this connection was created from.
 *
 * A copy made at the upgrade, valid until cwist_websocket_destroy() (for a
 * cwist_app_ws() handler: until the handler returns). It holds the method,
 * path, raw query, version, headers, parsed query and path parameters, and
 * the app and db pointers; it has no body and no socket (client_fd is -1).
 * Read headers with cwist_http_header_get(req->headers, name). Do not
 * modify or free it.
 *
 * @param ws Connection returned by a cwist_websocket_upgrade*() call or
 *           passed to a cwist_app_ws() handler.
 * @return The request, or NULL when @p ws is NULL or was not created by an
 *         upgrade.
 */
const cwist_http_request *cwist_websocket_request(const cwist_websocket *ws);

/**
 * @brief Receive a frame, blocking until data arrives or the socket closes.
 * @return `NULL` on error or if the connection was closed.
 */
cwist_ws_frame *cwist_websocket_receive(cwist_websocket *ws);

/**
 * @brief Send a frame with the specified opcode and payload.
 */
int cwist_websocket_send(cwist_websocket *ws, cwist_ws_opcode_t opcode, const uint8_t *data,
                         size_t len);

/** @brief One application-chosen piece of a fragmented message. */
typedef struct cwist_ws_fragment {
    const uint8_t *data; /**< Fragment bytes; may be NULL when len is 0. */
    size_t len;          /**< Number of bytes in this fragment. */
} cwist_ws_fragment;

/**
 * @brief Send one TEXT or BINARY message as RFC 6455 fragments.
 *
 * The application chooses the fragment boundaries. The first fragment is sent
 * with @p opcode and FIN clear, the middle fragments as CONTINUATION frames,
 * and the last fragment as a CONTINUATION frame with FIN set. One fragment is
 * sent as a single FIN frame, and zero fragments send one empty message.
 * Fragments may be empty. Text fragments may split a UTF-8 sequence; only the
 * reassembled message must be valid UTF-8.
 *
 * All arguments are checked before anything is written. The frames are
 * written back to back, so no control frame from this connection can land
 * inside the message. If a write fails part way, the peer holds an unfinished
 * message and the connection should be closed.
 *
 * @param ws WebSocket connection.
 * @param opcode CWIST_WS_FRAME_TEXT or CWIST_WS_FRAME_BINARY.
 * @param fragments Array of @p count fragments; may be NULL when @p count is 0.
 * @param count Number of fragments.
 * @return 0 on success, -1 on invalid arguments or a socket write failure.
 */
int cwist_websocket_send_fragments(cwist_websocket *ws, cwist_ws_opcode_t opcode,
                                   const cwist_ws_fragment *fragments, size_t count);

/**
 * @brief Send a large payload as sequenced binary frames.
 *
 * Splits @p data into chunks of @p chunk_payload_size (or smaller for the
 * final chunk), prefixes each chunk with the CWIST sequence header, and sends
 * every chunk as an independent binary frame.  The peer can reassemble the
 * original payload even when frames arrive out of order.
 *
 * @param ws WebSocket connection.
 * @param data Payload bytes.
 * @param len Payload length.
 * @param chunk_payload_size Maximum payload bytes per chunk (must be > 0).
 * @return 0 on success, -1 on failure.
 */
int cwist_websocket_send_sequenced(cwist_websocket *ws, const uint8_t *data, size_t len,
                                   uint16_t chunk_payload_size);

/**
 * @brief Receive and reassemble a sequenced binary message.
 *
 * Reads binary frames until every chunk of one sequenced message has arrived,
 * discarding duplicates and reordering out-of-order chunks.  The returned
 * buffer is heap-allocated and must be freed with cwist_free().
 *
 * @param ws WebSocket connection.
 * @param out_len Receives the length of the reassembled payload.
 * @return Newly allocated payload buffer, or NULL on error/incomplete message.
 */
uint8_t *cwist_websocket_receive_sequenced(cwist_websocket *ws, size_t *out_len);

/**
 * @brief Destroy a frame.
 */
void cwist_websocket_frame_destroy(cwist_ws_frame *frame);

/**
 * @brief Close the WebSocket connection.
 */
void cwist_websocket_close(cwist_websocket *ws);

/**
 * @brief Destroy the WebSocket context.
 */
void cwist_websocket_destroy(cwist_websocket *ws);

#endif
