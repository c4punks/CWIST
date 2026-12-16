/**
 * @file ws_async_internal.h
 * @brief Private wiring between the app layer (C1M upgrade path) and the
 * reactor-driven WebSocket implementation in websocket_async.c.
 *
 * Not part of the public API; native-only (pulls in reactor.h / sockets).
 */

#ifndef __CWIST_WS_ASYNC_INTERNAL_H__
#define __CWIST_WS_ASYNC_INTERNAL_H__

#include <cwist/net/websocket/websocket_async.h>
#include <cwist/sys/io/reactor.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/**
 * @brief Take ownership of a connected, upgraded fd and drive it reactively.
 *
 * Registers a one-shot read slot with the reactor and returns.  From then on
 * the reactor drains the socket without blocking and delivers each complete
 * message through @p on_message.  The HTTP layer must not touch the fd after
 * a successful attach (it returns CWIST_ASYNC_DETACH).
 *
 * @param fd Connected, upgraded client socket (set non-blocking here).
 * @param reactor Owning reactor.
 * @param on_message Per-message callback.
 * @param user_data Opaque pointer forwarded to the callback.
 * @param initial Bytes already read past the upgrade request (conn->rbuf);
 *                fed through the frame parser before the first reactor wait.
 * @param initial_len Number of valid bytes at @p initial (0 when none).
 * @return true when the fd was handed to the reactor path, false on failure
 *         (fd is closed and all state freed before returning).
 */
bool cwist_websocket_async_attach(int fd, cwist_reactor_t *reactor,
                                  cwist_ws_on_message_t on_message, void *user_data,
                                  const uint8_t *initial, size_t initial_len);

/**
 * @brief Attach variant that reports the connection handle and teardown.
 *
 * Identical to cwist_websocket_async_attach() plus an optional on_close hook
 * invoked exactly once on the reactor thread at final teardown (before the
 * connection state is freed), and a return value exposing the handle to the
 * caller.
 *
 * @return Connection handle on success, NULL on failure (fd closed and all
 *         state freed before returning).
 */
cwist_websocket_async *cwist_websocket_async_attach_ex(int fd, cwist_reactor_t *reactor,
                                                       cwist_ws_on_message_t on_message,
                                                       cwist_ws_on_close_t on_close,
                                                       void *user_data, const uint8_t *initial,
                                                       size_t initial_len);

/** Close with a specific status code (e.g. graphql-ws 4400-4429 range) on the
 *  wire, mirroring cwist_websocket_async_close() teardown semantics. */
void cwist_websocket_async_close_code(cwist_websocket_async *ws, uint16_t code);

/** Attach with open notification and a lower per-message receive limit.
 *  @p req, when not NULL, is copied and served by
 *  cwist_websocket_async_request() for the connection's lifetime. */
cwist_websocket_async *cwist_websocket_async_attach_full(
    int fd, cwist_reactor_t *reactor, cwist_ws_on_message_t on_message, cwist_ws_on_open_t on_open,
    cwist_ws_on_close_t on_close, void *user_data, const uint8_t *initial, size_t initial_len,
    size_t max_message_bytes, const cwist_http_request *req);

struct cwist_ws_async_tls_ops;

/**
 * @brief Attach variant for a connection upgraded on a TLS transport (wss).
 *
 * Reads and writes go through @p tls_ops on @p tls, and teardown closes the
 * transport through them. Ownership of @p tls moves to the connection, also
 * on failure.
 */
cwist_websocket_async *cwist_websocket_async_attach_tls(
    int fd, void *tls, const struct cwist_ws_async_tls_ops *tls_ops, cwist_reactor_t *reactor,
    cwist_ws_on_message_t on_message, cwist_ws_on_open_t on_open, cwist_ws_on_close_t on_close,
    void *user_data, const uint8_t *initial, size_t initial_len, size_t max_message_bytes,
    const cwist_http_request *req);

/** Test diagnostics: write the state of every idle sweep (dead flag, queued
 *  posts, linked connections, oldest activity and the current second) to
 *  @p out, one line per sweep. */
void cwist_websocket_async_debug_sweeps(FILE *out);

/** Reactor that drives @p ws; NULL when @p ws is NULL. */
cwist_reactor_t *cwist_ws_internal_async_reactor(const cwist_websocket_async *ws);

/**
 * Per-connection pointer for an in-tree protocol layered on an app route,
 * whose callbacks all receive the route's one user_data. Set it in on_open
 * and read it in on_message and on_close, on the reactor thread. NULL until
 * set. The connection does not own it.
 */
void cwist_ws_internal_async_set_protocol_data(cwist_websocket_async *ws, void *data);
void *cwist_ws_internal_async_protocol_data(const cwist_websocket_async *ws);

/** Bytes queued for a non-blocking send on the owning reactor thread. */
size_t cwist_websocket_async_buffered_amount(const cwist_websocket_async *ws);

#endif
