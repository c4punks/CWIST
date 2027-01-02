/**
 * @file conformance_server.c
 * @brief Server for the protocol conformance runs (scripts/ci/conformance.sh).
 *        Not part of the unit test suite.
 *
 * One process serves HTTP/1.1 and h2c on TCP (h2spec); with
 * CONFORMANCE_TLS_CERT and CONFORMANCE_TLS_KEY set, HTTP/1.1 and h2 over TLS
 * instead. CONFORMANCE_HTTP3 adds HTTP/3 on UDP with an ephemeral
 * certificate (h3spec); CONFORMANCE_H3_WT also registers a WebTransport
 * session handler, which turns on extended CONNECT and HTTP datagrams
 * (RFC 9297) for the cwist-conformance h3wt cases. WebSocket echo for
 * Autobahn TestSuite:
 * /sync through the blocking API (cwist_app_ws), /async through the reactor
 * API (cwist_app_ws_async). Both echo every text and binary message.
 */

#include <cwist/app.h>
#include <cwist/sys/app/app.h>
#include <cwist/net/http/async.h>
#include <cwist/net/http/http3.h>
#include <cwist/net/websocket/websocket.h>
#include <cwist/net/websocket/websocket_async.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static void hello(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_sstring_assign(res->body, "Hello, World!");
}

static void *slow_reply_thread(void *arg) {
    cwist_async *a = (cwist_async *)arg;
    struct timespec ts = {0, 400000000L}; /* 400 ms */
    nanosleep(&ts, NULL);
    cwist_async_respond(a, CWIST_HTTP_OK, "text/plain", "slow", 4);
    return NULL;
}

/* GET /slow: closes the receive side at once (when client sends FIN) while
 * keeping the stream open long enough for a late HTTP datagram (RFC 9297
 * section 2.1, h3wt-02) to arrive before lsquic evicts the stream. */
static void slow_hello(cwist_http_request *req, cwist_http_response *res) {
    cwist_async *a = cwist_async_defer(req, res);
    if (!a) {
        res->status_code = 500;
        cwist_sstring_assign(res->body, "defer failed");
        return;
    }
    pthread_t tid;
    if (pthread_create(&tid, NULL, slow_reply_thread, a) != 0) {
        cwist_async_abort(a, CWIST_HTTP_INTERNAL_ERROR);
        return;
    }
    pthread_detach(tid);
}

static void echo(cwist_http_request *req, cwist_http_response *res) {
    if (req->body && req->body->data)
        cwist_sstring_assign_len(res->body, req->body->data, req->body->size);
    else
        cwist_sstring_assign(res->body, "");
}

/* GET /headers: the request fields the protocol layer folds or maps, one per
 * line, so the conformance probes can check what the application sees. */
static void echo_headers(cwist_http_request *req, cwist_http_response *res) {
    static const char *const names[] = {"cookie", "host", "te", "content-length"};
    cwist_sstring_assign(res->body, "");
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        const char *v = cwist_http_header_get(req->headers, names[i]);
        cwist_sstring_append(res->body, names[i]);
        cwist_sstring_append(res->body, "=");
        cwist_sstring_append(res->body, v ? v : "(none)");
        cwist_sstring_append(res->body, "\n");
    }
}

static void sync_echo(cwist_websocket *ws) {
    while (!ws->is_closed) {
        cwist_ws_frame *frame = cwist_websocket_receive(ws);
        if (!frame) break;
        if (frame->opcode == CWIST_WS_FRAME_TEXT || frame->opcode == CWIST_WS_FRAME_BINARY)
            cwist_websocket_send(ws, frame->opcode, frame->payload, frame->payload_len);
        cwist_websocket_frame_destroy(frame);
    }
    /* The framework closes and frees ws when the handler returns. */
}

static void async_echo(cwist_websocket_async *ws, cwist_ws_frame *frame, void *user_data) {
    (void)user_data;
    if (frame->opcode == CWIST_WS_FRAME_TEXT || frame->opcode == CWIST_WS_FRAME_BINARY)
        cwist_websocket_async_send(ws, frame->opcode, frame->payload, frame->payload_len);
    cwist_websocket_frame_destroy(frame);
}

#ifdef CWIST_WEBTRANSPORT_SERVER
/* Accept every WebTransport session and do nothing with it. */
static void wt_session(cwist_http_request *req, cwist_http_response *res, void *session) {
    (void)req;
    (void)session;
    res->status_code = 200;
}
#endif

int main(int argc, char **argv) {
    int port = (argc > 1) ? atoi(argv[1]) : 8080;
    cwist_app *app = cwist_app_create();
    if (!app) return 1;
    const char *cert = getenv("CONFORMANCE_TLS_CERT");
    const char *key = getenv("CONFORMANCE_TLS_KEY");
    if (cert && key) {
        /* HTTP/2 over TLS (h2 by ALPN) instead of h2c. */
        if (cwist_app_use_https(app, cert, key).error.err_i16 != 0 ||
            cwist_app_use_https2(app, true).error.err_i16 != 0) {
            fprintf(stderr, "failed to enable HTTPS with HTTP/2\n");
            return 1;
        }
    } else if (cwist_app_use_http2(app, true).error.err_i16 != 0) {
        fprintf(stderr, "failed to enable h2c\n");
        return 1;
    }
    if (getenv("CONFORMANCE_HTTP3")) {
        if (cwist_app_use_http3(app, true).error.err_i16 != 0) {
            fprintf(stderr, "failed to enable HTTP/3\n");
            return 1;
        }
        /* Accept 0-RTT so h3spec can check the 0-RTT error cases. */
        cwist_http3_set_early_data(app->h3_ctx, true);
        if (getenv("CONFORMANCE_H3_WT")) {
#ifdef CWIST_WEBTRANSPORT_SERVER
            cwist_app_use_webtransport(app, wt_session);
#else
            fprintf(stderr, "CONFORMANCE_H3_WT needs a WebTransport server build\n");
            return 1;
#endif
        }
    }
    /* Static files for the HTTP semantics checks (REDbot). */
    const char *static_dir = getenv("CONFORMANCE_STATIC_DIR");
    if (static_dir) cwist_app_static(app, "/static", static_dir);
    cwist_app_get(app, "/", hello);
    cwist_app_get(app, "/slow", slow_hello);
    cwist_app_get(app, "/headers", echo_headers);
    cwist_app_post(app, "/", echo);
    cwist_app_ws(app, "/sync", sync_echo);
    cwist_app_ws_async(app, "/async", async_echo, NULL);
    fprintf(stderr, "conformance server on :%d\n", port);
    cwist_app_listen(app, port);
    cwist_app_destroy(app);
    return 0;
}
