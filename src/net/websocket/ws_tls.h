/**
 * @file ws_tls.h
 * @brief Private wiring for WebSocket over TLS (wss).
 *
 * websocket.c and websocket_async.c carry no TLS dependency (the fuzz
 * targets build them on their own). A connection upgraded on a TLS
 * transport is bound to a table of I/O functions instead; ws_tls.c provides
 * those functions on top of the HTTPS connection's SSL object.
 *
 * Not part of the public API.
 */

#ifndef CWIST_WS_TLS_H
#define CWIST_WS_TLS_H

#include <cwist/net/http/http.h>
#include <cwist/net/websocket/websocket.h>
#include <cwist/net/websocket/websocket_async.h>
#include "ws_deflate.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/** recv result: nothing arrived within the wait. */
#define WS_RECV_TIMEOUT (-2)

/** Blocking I/O for a cwist_websocket on a TLS transport. */
typedef struct cwist_ws_tls_ops {
    /** Read up to len bytes, waiting at most wait_ms (-1: no limit); 0 at end
     *  of stream, -1 on error, WS_RECV_TIMEOUT when nothing arrived. */
    ssize_t (*recv)(void *tls, void *buf, size_t len, int wait_ms);
    /** Write all len bytes; 0 on success, -1 on error. */
    int (*send_all)(void *tls, const void *buf, size_t len);
} cwist_ws_tls_ops;

/** Non-blocking I/O for a cwist_websocket_async on a TLS transport. Each
 *  call behaves like recv()/send() with MSG_DONTWAIT: >0 bytes, 0 at end of
 *  stream (recv only), or -1 with errno set (EAGAIN when it would block). */
typedef struct cwist_ws_async_tls_ops {
    ssize_t (*recv)(void *tls, void *buf, size_t len);
    ssize_t (*send)(void *tls, const void *buf, size_t len);
    /** Shut down TLS, close the fd and free the transport. */
    void (*close)(void *tls);
} cwist_ws_async_tls_ops;

/**
 * @brief Close a WebSocket's socket without turning the close into a reset.
 *
 * close() on a socket with unread received data makes the kernel answer
 * with RST, and the peer can then lose data it was still receiving (such as
 * the last echo before a protocol error). Send FIN, discard what is pending,
 * then close.
 */
void cwist_ws_internal_close_fd(int fd);

/** cwist_ws_internal_close_fd() without the close(), for a socket whose
 *  owner (the HTTP layer) closes it afterwards. */
void cwist_ws_internal_finish_fd(int fd);

/**
 * @brief Allocate a WebSocket wrapper for an already-upgraded fd.
 * @param neg permessage-deflate decision of the handshake, or NULL for none.
 * @return The wrapper, or NULL on allocation failure.
 */
cwist_websocket *cwist_ws_internal_new(int fd, const ws_deflate_negotiation *neg);

/** Allow-list entry that accepts an Origin whose scheme is the request's
 *  own (https on TLS, http otherwise) and whose host and port equal the
 *  request's Host header (the scheme's default port may be omitted). */
#define CWIST_WS_ORIGIN_SAME "same-origin"

/** Allow-list entry that accepts any Origin, and a request without one. */
#define CWIST_WS_ORIGIN_ANY "*"

/** How one upgrade is checked and negotiated. */
typedef struct cwist_ws_upgrade_policy {
    /** Accepted Origin values (exact match, CWIST_WS_ORIGIN_SAME or
     *  CWIST_WS_ORIGIN_ANY). NULL applies CWIST_WS_ALLOWED_ORIGINS, or when
     *  that is unset the default: same-origin, and a request without Origin
     *  is accepted. A list without CWIST_WS_ORIGIN_ANY rejects a request
     *  without Origin. */
    const char *const *allowed_origins;
    size_t origin_count;
    /** Never negotiate permessage-deflate. */
    bool no_deflate;
    /** The request arrived over TLS even if req->https_conn was already
     *  handed over (the scheme for the same-origin check). */
    bool tls;
} cwist_ws_upgrade_policy;

/** True when @p origin (scheme://host[:port]) has the request's scheme
 *  (https when @p tls, else http) and names the same host and port as the
 *  Host header value @p host. */
bool cwist_ws_internal_origin_matches_host(const char *origin, const char *host, bool tls);

/**
 * @brief cwist_websocket_upgrade_response_ex() that hands the deflate
 * decision back in @p neg instead of parking it in the fd table, for
 * callers that build the connection themselves (#1507).
 * @param policy Origin and extension policy, or NULL for none.
 */
bool cwist_ws_internal_upgrade_response(cwist_http_request *req, cwist_http_response *res,
                                        const cwist_ws_upgrade_policy *policy,
                                        ws_deflate_negotiation *neg);

/** cwist_websocket_upgrade_response() with @p policy: the deflate decision
 *  is parked in the fd table for the reactor attach path. */
bool cwist_ws_internal_upgrade_response_parked(cwist_http_request *req, cwist_http_response *res,
                                               const cwist_ws_upgrade_policy *policy);

/** cwist_websocket_upgrade_ex() with @p policy. */
cwist_websocket *cwist_ws_internal_upgrade(cwist_http_request *req, int client_fd,
                                           const cwist_ws_upgrade_policy *policy);

/** Drop any deflate decision cwist_websocket_upgrade_response() parked for
 *  @p fd, on paths that end without creating the connection. */
void cwist_ws_internal_forget_upgrade(int fd);

/**
 * @brief Route the blocking I/O of @p ws through @p ops on @p tls.
 *
 * The binding is dropped by cwist_websocket_destroy(). A connection is used
 * by one thread at a time, as for a plain socket.
 *
 * @return false on allocation failure.
 */
bool cwist_ws_internal_bind_tls(const cwist_websocket *ws, void *tls,
                                const cwist_ws_tls_ops *ops);

/**
 * @brief Validate the upgrade request on an HTTPS connection and send the
 * 101 (or the 426/403 rejection) over TLS.
 *
 * On success the returned wrapper reads and writes through the TLS
 * connection, which stays owned by the caller.
 *
 * @return The wrapper, or NULL when the upgrade failed.
 */
cwist_websocket *cwist_ws_internal_upgrade_tls(cwist_http_request *req, void *https_conn,
                                               const cwist_ws_upgrade_policy *policy);

/** Payload of the keepalive Ping both paths send; the matching Pong is
 *  consumed and never handed to the application. */
#define CWIST_WS_KEEPALIVE_PAYLOAD "cwist-keepalive"
#define CWIST_WS_KEEPALIVE_PAYLOAD_LEN (sizeof(CWIST_WS_KEEPALIVE_PAYLOAD) - 1)

/** CWIST_WS_PING_INTERVAL_SEC in seconds (0: no keepalive Ping). */
uint32_t cwist_ws_internal_ping_interval_sec(void);

/**
 * @brief Copy what a handler may read from the upgrade request: method,
 * path, raw query, version, headers, parsed query and path parameters, and
 * the app and db pointers. The copy owns no socket (client_fd is -1) and
 * is released with cwist_http_request_destroy().
 * @return The copy, or NULL on allocation failure.
 */
cwist_http_request *cwist_ws_internal_request_copy(const cwist_http_request *req);

/** Keep @p req (owned from here on, also on failure) as the upgrade request
 *  of @p ws until cwist_websocket_destroy(). */
bool cwist_ws_internal_bind_request(const cwist_websocket *ws, cwist_http_request *req);

/** The non-blocking TLS I/O functions for @p https_conn's async path. */
const cwist_ws_async_tls_ops *cwist_ws_internal_async_tls_ops(void);

#endif
