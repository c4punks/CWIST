/**
 * @file ws_tls.c
 * @brief WebSocket over TLS (wss): I/O on an HTTPS connection's SSL object.
 *
 * The blocking path (cwist_app_ws) and the reactor path (cwist_app_ws_async)
 * both run over a cwist_https_connection once the upgrade completed. The
 * blocking functions wait in poll() between SSL calls, because the HTTPS
 * writer leaves the fd non-blocking; the reactor functions never wait.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "ws_tls.h"

#include <cwist/core/mem/alloc.h>
#include <cwist/net/http/https.h>
#include "../http/async_internal.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

static int ws_tls_clamp(size_t len) {
    return len > (size_t)INT_MAX ? INT_MAX : (int)len;
}

/* Wait until the fd is ready for what SSL asked for; false on error. */
static bool ws_tls_wait(int fd, int ssl_err) {
    struct pollfd p = {.fd = fd, .events = ssl_err == SSL_ERROR_WANT_WRITE ? POLLOUT : POLLIN};
    for (;;) {
        int rc = poll(&p, 1, -1);
        if (rc > 0) return true;
        if (rc < 0 && errno != EINTR) return false;
    }
}

static ssize_t ws_tls_recv_blocking(void *tls, void *buf, size_t len) {
    cwist_https_connection *conn = (cwist_https_connection *)tls;
    for (;;) {
        ERR_clear_error();
        int n = SSL_read(conn->ssl, buf, ws_tls_clamp(len));
        if (n > 0) return n;
        int err = SSL_get_error(conn->ssl, n);
        if (err == SSL_ERROR_ZERO_RETURN) return 0;
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
            if (!ws_tls_wait(conn->fd, err)) return -1;
            continue;
        }
        if (err == SSL_ERROR_SYSCALL && n == 0) return 0; /* EOF without close_notify */
        if (err == SSL_ERROR_SYSCALL && errno == EINTR) continue;
        return -1;
    }
}

static int ws_tls_send_all_blocking(void *tls, const void *buf, size_t len) {
    cwist_https_connection *conn = (cwist_https_connection *)tls;
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ERR_clear_error();
        int n = SSL_write(conn->ssl, p, ws_tls_clamp(len));
        if (n > 0) {
            p += n;
            len -= (size_t)n;
            continue;
        }
        int err = SSL_get_error(conn->ssl, n);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
            if (!ws_tls_wait(conn->fd, err)) return -1;
            continue;
        }
        if (err == SSL_ERROR_SYSCALL && errno == EINTR) continue;
        return -1;
    }
    return 0;
}

static const cwist_ws_tls_ops g_ws_tls_blocking_ops = {
    .recv = ws_tls_recv_blocking,
    .send_all = ws_tls_send_all_blocking,
};

cwist_websocket *cwist_ws_internal_upgrade_tls(cwist_http_request *req, void *https_conn) {
    cwist_https_connection *conn = (cwist_https_connection *)https_conn;
    if (!req || !conn || !conn->ssl) return NULL;
    cwist_http_response *res = cwist_http_response_create();
    if (!res) return NULL;
    bool ok = cwist_websocket_upgrade_response(req, res);
    if (!ok && res->status_code != CWIST_HTTP_UPGRADE_REQUIRED &&
        res->status_code != CWIST_HTTP_FORBIDDEN) {
        cwist_http_response_destroy(res);
        return NULL;
    }
    cwist_error_t err = cwist_https_send_response(conn, res);
    cwist_http_response_destroy(res);
    if (!ok || !cwist_error_is_ok(&err)) {
        cwist_error_dispose(&err);
        return NULL;
    }
    cwist_error_dispose(&err);
    req->upgraded = true;
    cwist_websocket *ws = cwist_ws_internal_new(conn->fd);
    if (!ws) return NULL;
    if (!cwist_ws_internal_bind_tls(ws, conn, &g_ws_tls_blocking_ops)) {
        cwist_websocket_destroy(ws);
        return NULL;
    }
    return ws;
}

/* --- Reactor path -------------------------------------------------------- */

static ssize_t ws_tls_recv_nb(void *tls, void *buf, size_t len) {
    cwist_https_connection *conn = (cwist_https_connection *)tls;
    ERR_clear_error();
    int n = SSL_read(conn->ssl, buf, ws_tls_clamp(len));
    if (n > 0) return n;
    int err = SSL_get_error(conn->ssl, n);
    if (err == SSL_ERROR_ZERO_RETURN) return 0;
    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
        errno = EAGAIN;
        return -1;
    }
    if (err == SSL_ERROR_SYSCALL && n == 0) return 0; /* EOF without close_notify */
    if (err != SSL_ERROR_SYSCALL) errno = EPROTO;
    return -1;
}

static ssize_t ws_tls_send_nb(void *tls, const void *buf, size_t len) {
    cwist_https_connection *conn = (cwist_https_connection *)tls;
    ERR_clear_error();
    int n = SSL_write(conn->ssl, buf, ws_tls_clamp(len));
    if (n > 0) return n;
    int err = SSL_get_error(conn->ssl, n);
    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
        errno = EAGAIN;
        return -1;
    }
    if (err != SSL_ERROR_SYSCALL) errno = EPIPE;
    return -1;
}

static void ws_tls_close_nb(void *tls) {
    cwist_https_close_connection((cwist_https_connection *)tls);
}

static const cwist_ws_async_tls_ops g_ws_tls_async_ops = {
    .recv = ws_tls_recv_nb,
    .send = ws_tls_send_nb,
    .close = ws_tls_close_nb,
};

const cwist_ws_async_tls_ops *cwist_ws_internal_async_tls_ops(void) {
    return &g_ws_tls_async_ops;
}
