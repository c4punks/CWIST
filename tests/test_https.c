#include <cwist/sys/app/app.h>
#include <cwist/sys/app/shutdown.h>
#include <cwist/net/http/https.h>
#include <cwist/net/http/async.h>
#include <cwist/security/tls/ech.h>
#include "../src/core/utils/buffer.h"
#ifndef CWIST_TLS_MBEDTLS
#include <openssl/hpke.h>
#include <openssl/x509.h>
#endif
#include <assert.h>
#include <arpa/inet.h>
#include <limits.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>

static const char *TEST_CERT = "example/othello-web/server.crt";
static const char *TEST_KEY = "example/othello-web/server.key";

typedef struct alpn_server_ctx {
    int fd;
    cwist_https_context *ctx;
    cwist_https_protocol protocol;
    cwist_error_t result;
} alpn_server_ctx;

typedef struct aia_server_ctx {
    int listen_fd;
    const char *cert_path;
    bool served;
} aia_server_ctx;

static void *alpn_server_thread(void *arg) {
    alpn_server_ctx *server = arg;
    cwist_https_connection *conn = NULL;
    server->result = cwist_https_accept(server->ctx, server->fd, &conn);
    if (server->result.errtype == CWIST_ERR_INT16 && server->result.error.err_i16 == 0) {
        server->protocol = cwist_https_connection_protocol(conn);
        cwist_https_close_connection(conn);
    } else {
        close(server->fd);
    }
    return NULL;
}

static void run_alpn_client(int fd, const unsigned char *protos, unsigned int protos_len) {
    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, fd) == 1);
    if (protos && protos_len > 0) {
        assert(SSL_set_alpn_protos(client, protos, protos_len) == 0);
    }
    assert(SSL_connect(client) == 1);
    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(fd);
}

static void test_https_defaults(void) {
    printf("Testing HTTPS defaults...\n");
    cwist_https_context *ctx = NULL;
    cwist_error_t err = cwist_https_init_context(&ctx, TEST_CERT, TEST_KEY);
    assert(err.errtype == CWIST_ERR_INT16);
    assert(err.error.err_i16 == 0);
    assert(ctx != NULL);
    assert(ctx->http2_enabled == false);
    assert(SSL_CTX_get_min_proto_version(ctx->ctx) == TLS1_2_VERSION);
    cwist_https_destroy_context(ctx);
    printf("Passed HTTPS defaults.\n");
}

static void test_https_alpn_negotiates_h2_and_http11_fallback(void) {
    printf("Testing HTTPS ALPN negotiation and HTTP/1.1 fallback...\n");
    cwist_https_options options = {.enable_http2 = true};
    cwist_https_context *ctx = NULL;
    cwist_error_t err =
        cwist_https_init_context_with_options(&ctx, TEST_CERT, TEST_KEY, &options, NULL);
    assert(err.errtype == CWIST_ERR_INT16);
    assert(err.error.err_i16 == 0);

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    alpn_server_ctx h2_server = {.fd = sv[0], .ctx = ctx, .protocol = CWIST_HTTPS_PROTOCOL_NONE};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, alpn_server_thread, &h2_server) == 0);
    static const unsigned char h2_client_alpn[] = "\x02h2\x08http/1.1";
    run_alpn_client(sv[1], h2_client_alpn, sizeof(h2_client_alpn) - 1);
    pthread_join(tid, NULL);
    assert(h2_server.protocol == CWIST_HTTPS_PROTOCOL_HTTP2);

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    alpn_server_ctx http11_server = {
        .fd = sv[0], .ctx = ctx, .protocol = CWIST_HTTPS_PROTOCOL_NONE};
    assert(pthread_create(&tid, NULL, alpn_server_thread, &http11_server) == 0);
    static const unsigned char http11_client_alpn[] = "\x08http/1.1";
    run_alpn_client(sv[1], http11_client_alpn, sizeof(http11_client_alpn) - 1);
    pthread_join(tid, NULL);
    assert(http11_server.protocol == CWIST_HTTPS_PROTOCOL_HTTP11);

    cwist_https_destroy_context(ctx);
    printf("Passed HTTPS ALPN negotiation and HTTP/1.1 fallback.\n");
}

static void test_app_http2_toggle_rebuilds_context(void) {
    printf("Testing HTTPS/2 toggle context rebuild...\n");
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    assert(app->use_https2 == false);

    cwist_error_t err = cwist_app_use_https2(app, true);
    assert(err.errtype == CWIST_ERR_INT16);
    assert(err.error.err_i16 == 0);
    assert(app->use_https2 == true);
    assert(app->ssl_ctx == NULL);

    err = cwist_app_use_https(app, TEST_CERT, TEST_KEY);
    assert(err.errtype == CWIST_ERR_INT16);
    assert(err.error.err_i16 == 0);
    assert(app->ssl_ctx != NULL);
    assert(app->ssl_ctx->http2_enabled == true);

    err = cwist_app_use_https2(app, false);
    assert(err.errtype == CWIST_ERR_INT16);
    assert(err.error.err_i16 == 0);
    assert(app->ssl_ctx != NULL);
    assert(app->ssl_ctx->http2_enabled == false);

    cwist_app_destroy(app);
    printf("Passed HTTPS/2 toggle context rebuild.\n");
}

#ifndef CWIST_TLS_MBEDTLS
/* AIA intermediate autoload test helpers; the feature is BoringSSL-only, so
 * none of this compiles on the mbedTLS backend. */
static bool run_cmd(const char *cmd) {
    return system(cmd) == 0;
}

static bool join_path(char *dst, size_t dst_len, const char *dir, const char *name) {
    size_t dir_len = strlen(dir);
    size_t name_len = strlen(name);
    if (dir_len + 1 + name_len + 1 > dst_len) return false;
    memcpy(dst, dir, dir_len);
    dst[dir_len] = '/';
    memcpy(dst + dir_len + 1, name, name_len);
    dst[dir_len + 1 + name_len] = '\0';
    return true;
}

static bool write_text_file(const char *path, const char *data) {
    FILE *fp = fopen(path, "w");
    if (!fp) return false;
    bool ok = fputs(data, fp) >= 0;
    ok = fclose(fp) == 0 && ok;
    return ok;
}

static void remove_tree(const char *dir) {
    char cmd[PATH_MAX + 32];
    snprintf(cmd, sizeof(cmd), "rm -rf -- %s", dir);
    if (system(cmd) == -1) perror("system");
}

static bool create_aia_listener(int *out_fd, unsigned short *out_port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;

    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return false;
    }
    if (listen(fd, 1) != 0) {
        close(fd);
        return false;
    }

    socklen_t addr_len = sizeof(addr);
    if (getsockname(fd, (struct sockaddr *)&addr, &addr_len) != 0) {
        close(fd);
        return false;
    }

    *out_fd = fd;
    *out_port = ntohs(addr.sin_port);
    return true;
}

static void *aia_cert_server_thread(void *arg) {
    aia_server_ctx *server = arg;
    struct pollfd pfd = {.fd = server->listen_fd, .events = POLLIN};
    if (poll(&pfd, 1, 5000) <= 0) {
        close(server->listen_fd);
        return NULL;
    }

    int client_fd = accept(server->listen_fd, NULL, NULL);
    if (client_fd < 0) {
        close(server->listen_fd);
        return NULL;
    }

    char request_buf[1024];
    ssize_t got = read(client_fd, request_buf, sizeof(request_buf));
    (void)got;

    FILE *fp = fopen(server->cert_path, "rb");
    if (!fp) {
        close(client_fd);
        close(server->listen_fd);
        return NULL;
    }
    fseek(fp, 0, SEEK_END);
    long cert_len = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (cert_len <= 0) {
        fclose(fp);
        close(client_fd);
        close(server->listen_fd);
        return NULL;
    }

    char *cert = malloc((size_t)cert_len);
    if (!cert) {
        fclose(fp);
        close(client_fd);
        close(server->listen_fd);
        return NULL;
    }
    size_t read_len = fread(cert, 1, (size_t)cert_len, fp);
    fclose(fp);
    if (read_len != (size_t)cert_len) {
        free(cert);
        close(client_fd);
        close(server->listen_fd);
        return NULL;
    }

    dprintf(client_fd,
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: application/pem-certificate\r\n"
            "Content-Length: %ld\r\n"
            "Connection: close\r\n"
            "\r\n",
            cert_len);
    size_t sent = 0;
    while (sent < (size_t)cert_len) {
        ssize_t n = write(client_fd, cert + sent, (size_t)cert_len - sent);
        if (n <= 0) break;
        sent += (size_t)n;
    }

    server->served = sent == (size_t)cert_len;
    free(cert);
    close(client_fd);
    close(server->listen_fd);
    return NULL;
}

static bool generate_aia_chain_fixture(char *dir, size_t dir_len, const char *leaf_aia_url,
                                       char *leaf_cert, size_t leaf_cert_len, char *leaf_key,
                                       size_t leaf_key_len, char *intermediate_cert,
                                       size_t intermediate_cert_len) {
    char template[] = "/tmp/cwist_tls_chain_XXXXXX";
    char *tmp = mkdtemp(template);
    if (!tmp) return false;
    snprintf(dir, dir_len, "%s", tmp);

    char root_key[PATH_MAX], root_cert[PATH_MAX];
    char int_key[PATH_MAX], int_csr[PATH_MAX], int_ext[PATH_MAX];
    char leaf_csr[PATH_MAX], leaf_ext[PATH_MAX];
    if (!join_path(root_key, sizeof(root_key), dir, "root.key") ||
        !join_path(root_cert, sizeof(root_cert), dir, "root.crt") ||
        !join_path(int_key, sizeof(int_key), dir, "intermediate.key") ||
        !join_path(int_csr, sizeof(int_csr), dir, "intermediate.csr") ||
        !join_path(int_ext, sizeof(int_ext), dir, "intermediate.ext") ||
        !join_path(intermediate_cert, intermediate_cert_len, dir, "intermediate.crt") ||
        !join_path(leaf_key, leaf_key_len, dir, "leaf.key") ||
        !join_path(leaf_csr, sizeof(leaf_csr), dir, "leaf.csr") ||
        !join_path(leaf_cert, leaf_cert_len, dir, "leaf.crt") ||
        !join_path(leaf_ext, sizeof(leaf_ext), dir, "leaf.ext")) {
        return false;
    }

    const char *int_ext_data = "basicConstraints=critical,CA:TRUE,pathlen:0\n"
                               "keyUsage=critical,keyCertSign,cRLSign\n"
                               "subjectKeyIdentifier=hash\n"
                               "authorityKeyIdentifier=keyid,issuer\n";
    if (!write_text_file(int_ext, int_ext_data)) return false;

    char leaf_ext_data[1024];
    snprintf(leaf_ext_data, sizeof(leaf_ext_data),
             "basicConstraints=critical,CA:FALSE\n"
             "keyUsage=critical,digitalSignature,keyEncipherment\n"
             "extendedKeyUsage=serverAuth\n"
             "subjectAltName=DNS:localhost,IP:127.0.0.1\n"
             "authorityInfoAccess=caIssuers;URI:%s\n",
             leaf_aia_url);
    if (!write_text_file(leaf_ext, leaf_ext_data)) return false;

    char cmd[32768];
    snprintf(cmd, sizeof(cmd),
             "openssl req -x509 -newkey rsa:2048 -nodes -keyout %s -out %s "
             "-days 1 -sha256 -subj /CN=CWIST-Test-Root "
             "-addext basicConstraints=critical,CA:TRUE,pathlen:1 "
             "-addext keyUsage=critical,keyCertSign,cRLSign >/dev/null 2>&1",
             root_key, root_cert);
    if (!run_cmd(cmd)) return false;

    snprintf(cmd, sizeof(cmd),
             "openssl req -newkey rsa:2048 -nodes -keyout %s -out %s "
             "-subj /CN=CWIST-Test-Intermediate >/dev/null 2>&1",
             int_key, int_csr);
    if (!run_cmd(cmd)) return false;

    snprintf(cmd, sizeof(cmd),
             "openssl x509 -req -in %s -CA %s -CAkey %s -CAcreateserial "
             "-out %s -days 1 -sha256 -extfile %s >/dev/null 2>&1",
             int_csr, root_cert, root_key, intermediate_cert, int_ext);
    if (!run_cmd(cmd)) return false;

    snprintf(cmd, sizeof(cmd),
             "openssl req -newkey rsa:2048 -nodes -keyout %s -out %s "
             "-subj /CN=localhost >/dev/null 2>&1",
             leaf_key, leaf_csr);
    if (!run_cmd(cmd)) return false;

    snprintf(cmd, sizeof(cmd),
             "openssl x509 -req -in %s -CA %s -CAkey %s -CAcreateserial "
             "-out %s -days 1 -sha256 -extfile %s >/dev/null 2>&1",
             leaf_csr, intermediate_cert, int_key, leaf_cert, leaf_ext);
    if (!run_cmd(cmd)) return false;
    return true;
}

static void test_https_autoloads_aia_intermediate(void) {
    printf("Testing HTTPS AIA intermediate autoload...\n");
    if (!run_cmd("command -v openssl >/dev/null 2>&1")) {
        printf("Skipping HTTPS AIA intermediate autoload; openssl CLI not found.\n");
        return;
    }

    int listen_fd = -1;
    unsigned short port = 0;
    assert(create_aia_listener(&listen_fd, &port));

    char aia_url[128];
    snprintf(aia_url, sizeof(aia_url), "http://127.0.0.1:%u/intermediate.crt", port);

    char tmp_dir[PATH_MAX], leaf_cert[PATH_MAX], leaf_key[PATH_MAX], intermediate_cert[PATH_MAX];
    bool generated = generate_aia_chain_fixture(tmp_dir, sizeof(tmp_dir), aia_url, leaf_cert,
                                                sizeof(leaf_cert), leaf_key, sizeof(leaf_key),
                                                intermediate_cert, sizeof(intermediate_cert));
    assert(generated);

    aia_server_ctx server = {
        .listen_fd = listen_fd, .cert_path = intermediate_cert, .served = false};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, aia_cert_server_thread, &server) == 0);

    cwist_https_context *ctx = NULL;
    cwist_error_t err = cwist_https_init_context(&ctx, leaf_cert, leaf_key);
    pthread_join(tid, NULL);

    /* Loopback AIA URLs are blocked by SSRF hardening (#1706): context init
     * still succeeds with the leaf cert, without connecting to 127.0.0.1. */
    assert(!server.served);
    assert(err.errtype == CWIST_ERR_INT16);
    assert(err.error.err_i16 == 0);
    assert(ctx != NULL);

    STACK_OF(X509) *chain = NULL;
    assert(SSL_CTX_get0_chain_certs(ctx->ctx, &chain) == 1);
    assert(chain == NULL || sk_X509_num(chain) == 0);

    cwist_https_destroy_context(ctx);
    remove_tree(tmp_dir);
    printf("Passed HTTPS AIA loopback SSRF rejection.\n");
}
#endif /* !CWIST_TLS_MBEDTLS */

static void *async_https_worker_fn(void *arg) {
    cwist_async *a = (cwist_async *)arg;
    usleep(20000);
    cwist_async_respond(a, CWIST_HTTP_OK, "text/plain", "async-https-ok", 14);
    return NULL;
}

static void async_https_route(cwist_http_request *req, cwist_http_response *res) {
    cwist_async *a = cwist_async_defer(req, res);
    assert(a != NULL);
    pthread_t t;
    assert(pthread_create(&t, NULL, async_https_worker_fn, a) == 0);
    pthread_detach(t);
}

static void normal_https_route(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_OK;
    cwist_sstring_assign(res->body, "normal-https-ok");
    cwist_http_header_add(&res->headers, "Content-Type", "text/plain");
}

static int ssl_read_http_response(SSL *client, char *buf, size_t buf_size) {
    size_t total = 0;
    while (total < buf_size - 1) {
        int n = SSL_read(client, buf + total, (int)(buf_size - 1 - total));
        if (n <= 0) break;
        total += (size_t)n;
        buf[total] = '\0';
        char *hdr_end = strstr(buf, "\r\n\r\n");
        if (hdr_end) {
            char *cl = strstr(buf, "Content-Length: ");
            if (!cl) cl = strstr(buf, "content-length: ");
            size_t body_len = 0;
            if (cl) {
                body_len = (size_t)atol(cl + 16);
            }
            size_t received_body = total - ((hdr_end + 4) - buf);
            if (received_body >= body_len) break;
        }
    }
    return (int)total;
}

/* Completes before the dispatcher acks, so the completion runs inside the
 * ack on the pool worker itself and closes or resubmits the connection
 * before the worker's handler returns (fly.board's cached-response path). */
static void sync_async_https_route(cwist_http_request *req, cwist_http_response *res) {
    cwist_async *a = cwist_async_defer(req, res);
    assert(a != NULL);
    cwist_async_respond(a, CWIST_HTTP_OK, "text/plain", "sync-async-ok", 13);
}

static void run_sync_defer_round(cwist_app *app, const char *conn_hdr, int follow_up) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    https_pool_submit(sv[0], app->ssl_ctx, app->https_request_handler, app);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    char req[160];
    snprintf(req, sizeof(req),
             "GET /defer-sync HTTP/1.1\r\nHost: localhost\r\nConnection: %s\r\n\r\n", conn_hdr);
    assert(SSL_write(client, req, (int)strlen(req)) > 0);
    char buf[1024];
    memset(buf, 0, sizeof(buf));
    assert(ssl_read_http_response(client, buf, sizeof(buf)) > 0);
    assert(strstr(buf, "sync-async-ok") != NULL);

    if (follow_up) {
        const char *req2 = "GET /normal HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
        assert(SSL_write(client, req2, (int)strlen(req2)) > 0);
        memset(buf, 0, sizeof(buf));
        assert(ssl_read_http_response(client, buf, sizeof(buf)) > 0);
        assert(strstr(buf, "normal-https-ok") != NULL);
    }

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);
}

static void test_https_async_defer_completes_before_ack(void) {
    printf("Testing HTTPS async defer completed before dispatch ack...\n");
    assert(https_pool_init() == 0);

    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    cwist_error_t err = cwist_app_use_https(app, TEST_CERT, TEST_KEY);
    assert(cwist_error_is_ok(&err));
    cwist_app_get(app, "/defer-sync", sync_async_https_route);
    cwist_app_get(app, "/normal", normal_https_route);

    /* close: the completion frees the conn inside the ack. keep-alive: it
     * resubmits the conn to the pool inside the ack. Either way the worker
     * must not touch the conn once the handler returns. */
    for (int i = 0; i < 50; i++) {
        run_sync_defer_round(app, "close", 0);
        run_sync_defer_round(app, "keep-alive", 1);
    }
    usleep(200000); /* let resubmitted conns drain before the app goes away */

    cwist_app_destroy(app);
    printf("Passed HTTPS async defer completed before dispatch ack.\n");
}

static void test_https_async_defer(void) {
    printf("Testing HTTPS async defer and keep-alive...\n");
    assert(https_pool_init() == 0);

    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    cwist_error_t err = cwist_app_use_https(app, TEST_CERT, TEST_KEY);
    assert(cwist_error_is_ok(&err));

    cwist_app_get(app, "/defer", async_https_route);
    cwist_app_get(app, "/normal", normal_https_route);

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    https_pool_submit(sv[0], app->ssl_ctx, app->https_request_handler, app);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    // 1. Send deferred request
    const char *req1 = "GET /defer HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n";
    assert(SSL_write(client, req1, (int)strlen(req1)) > 0);

    char buf[1024];
    memset(buf, 0, sizeof(buf));
    int n = ssl_read_http_response(client, buf, sizeof(buf));
    assert(n > 0);
    assert(strstr(buf, "200 OK") != NULL);
    assert(strstr(buf, "async-https-ok") != NULL);

    // 2. Send follow-up request on same TLS connection (verifying keep-alive re-arm)
    const char *req2 = "GET /normal HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    assert(SSL_write(client, req2, (int)strlen(req2)) > 0);

    memset(buf, 0, sizeof(buf));
    n = ssl_read_http_response(client, buf, sizeof(buf));
    assert(n > 0);
    assert(strstr(buf, "200 OK") != NULL);
    assert(strstr(buf, "normal-https-ok") != NULL);

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);

    cwist_app_destroy(app);
    printf("Passed HTTPS async defer and keep-alive.\n");
}

typedef enum https_write_case {
    HTTPS_WRITE_NORMAL,
    HTTPS_WRITE_DEADLINE,
    HTTPS_WRITE_POOL_CANCEL,
    HTTPS_WRITE_APP_CANCEL
} https_write_case;

typedef struct https_write_server_ctx {
    int fd;
    cwist_https_context *ctx;
    cwist_error_t result;
    _Atomic bool done;
} https_write_server_ctx;

static uint64_t https_test_now_ms(void) {
    struct timespec ts;
    assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void *https_write_server(void *arg) {
    https_write_server_ctx *server = arg;
    cwist_https_connection *conn = NULL;
    cwist_error_t err = cwist_https_accept(server->ctx, server->fd, &conn);
    assert(cwist_error_is_ok(&err));

    const size_t body_len = 8U * 1024U * 1024U;
    char *body = malloc(body_len);
    assert(body != NULL);
    memset(body, 'x', body_len);
    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);
    cwist_http_response_set_body_ptr(res, body, body_len);
    server->result = cwist_https_send_response(conn, res);
    cwist_http_response_destroy(res);
    cwist_https_close_connection(conn);
    free(body);
    atomic_store(&server->done, true);
    return NULL;
}

static void run_https_write_case(https_write_case mode) {
    setenv("CWIST_HTTPS_WRITE_TIMEOUT_MS", mode == HTTPS_WRITE_DEADLINE ? "300" : "5000", 1);
    if (mode == HTTPS_WRITE_POOL_CANCEL) assert(https_pool_init() == 0);

    cwist_https_context *ctx = NULL;
    cwist_error_t err = cwist_https_init_context(&ctx, TEST_CERT, TEST_KEY);
    assert(cwist_error_is_ok(&err));
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    https_write_server_ctx server = {
        .fd = sv[0], .ctx = ctx, .result = make_error(CWIST_ERR_INT16)};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, https_write_server, &server) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    uint64_t started = https_test_now_ms();
    size_t received = 0;
    if (mode == HTTPS_WRITE_NORMAL) {
        char buf[65536];
        int n;
        while ((n = SSL_read(client, buf, sizeof(buf))) > 0) received += (size_t)n;
    } else if (mode == HTTPS_WRITE_DEADLINE) {
        char byte;
        while (!atomic_load(&server.done)) {
            int n = SSL_read(client, &byte, 1);
            if (n > 0) received++;
            usleep(20000);
        }
    } else {
        usleep(100000);
        if (mode == HTTPS_WRITE_POOL_CANCEL)
            https_pool_destroy();
        else
            cwist_shutdown_request();
    }

    pthread_join(tid, NULL);
    uint64_t elapsed = https_test_now_ms() - started;
    if (mode == HTTPS_WRITE_NORMAL) {
        assert(cwist_error_is_ok(&server.result));
        assert(received >= 8U * 1024U * 1024U);
    } else {
        assert(!cwist_error_is_ok(&server.result));
        assert(elapsed < 3000);
        if (mode == HTTPS_WRITE_DEADLINE) assert(received > 0);
    }

    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);
    cwist_https_destroy_context(ctx);
}

static void run_https_write_case_forked(https_write_case mode) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        run_https_write_case(mode);
        _exit(0);
    }
    int status = 0;
    for (int i = 0; i < 200; ++i) {
        pid_t got = waitpid(pid, &status, WNOHANG);
        assert(got == 0 || got == pid);
        if (got == pid) {
            assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
            return;
        }
        usleep(50000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    assert(false && "HTTPS write case exceeded its deadline");
}

static void test_https_write_deadlines(void) {
    printf("Testing HTTPS response write deadlines and cancellation...\n");
    run_https_write_case_forked(HTTPS_WRITE_NORMAL);
    run_https_write_case_forked(HTTPS_WRITE_DEADLINE);
    run_https_write_case_forked(HTTPS_WRITE_POOL_CANCEL);
    run_https_write_case_forked(HTTPS_WRITE_APP_CANCEL);
    printf("Passed HTTPS response write deadlines and cancellation.\n");
}

static void *https_no_content_server(void *arg) {
    https_write_server_ctx *server = arg;
    cwist_https_connection *conn = NULL;
    cwist_error_t err = cwist_https_accept(server->ctx, server->fd, &conn);
    assert(cwist_error_is_ok(&err));
    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);
    res->status_code = 204;
    cwist_http_header_add(&res->headers, "Content-Length", "15");
    cwist_sstring_assign(res->body, "forbidden-body");
    server->result = cwist_https_send_response(conn, res);
    cwist_http_response_destroy(res);
    cwist_https_close_connection(conn);
    atomic_store(&server->done, true);
    return NULL;
}

static void test_https_no_content_response(void) {
    cwist_https_context *ctx = NULL;
    cwist_error_t err = cwist_https_init_context(&ctx, TEST_CERT, TEST_KEY);
    assert(cwist_error_is_ok(&err));
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    https_write_server_ctx server = {
        .fd = sv[0], .ctx = ctx, .result = make_error(CWIST_ERR_INT16)};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, https_no_content_server, &server) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);
    char buf[4096];
    size_t used = 0;
    int n;
    while ((n = SSL_read(client, buf + used, sizeof(buf) - 1 - used)) > 0) used += (size_t)n;
    buf[used] = '\0';
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);
    pthread_join(tid, NULL);
    cwist_https_destroy_context(ctx);
    assert(cwist_error_is_ok(&server.result));
    assert(strncmp(buf, "HTTP/1.1 204 ", 13) == 0);
    assert(strstr(buf, "forbidden-body") == NULL);
    assert(strstr(buf, "Content-Length") == NULL);
    printf("Passed HTTPS no-content response suppression.\n");
}

int https_pool_init(void);
void https_pool_destroy(void);

/* A stopped pool does not cancel later stand-alone writes: the same
 * response is sent after the pool an app would use has come and gone. */
static void test_https_send_after_pool_stop(void) {
    assert(https_pool_init() == 0);
    https_pool_destroy();
    test_https_no_content_response();
    printf("Passed HTTPS stand-alone send after the pool stopped.\n");
}

static void test_internal_buffer_growth(void) {
    static const size_t targets[] = {1, 4096, 16384, 65536, 65537, 131073};
    static const size_t capacities[] = {4096, 4096, 16384, 65536, 131072, 262144};
    char block[65536];
    memset(block, 'b', sizeof(block));
    cwist_buffer b;
    cwist_buffer_init(&b);
    for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); ++i) {
        assert(cwist_buffer_append(&b, block, targets[i] - b.len));
        assert(b.len == targets[i]);
        assert(b.capacity == capacities[i]);
    }
    cwist_buffer_destroy(&b);
    assert(b.data == NULL && b.len == 0 && b.capacity == 0);
}

/* --- HTTP/1 over TLS receiver (cwist_https_receive_request) ------------- */

#define RECV_MAX_REQS 4

typedef struct https_recv_server_ctx {
    int fd;
    cwist_https_context *ctx;
    int count;
    char path[RECV_MAX_REQS][64];
    size_t body_len[RECV_MAX_REQS];
    char body[RECV_MAX_REQS][128];
} https_recv_server_ctx;

/* Serve requests with the blocking TLS receiver until it returns NULL. */
static void *https_recv_server(void *arg) {
    https_recv_server_ctx *server = arg;
    cwist_https_connection *conn = NULL;
    cwist_error_t err = cwist_https_accept(server->ctx, server->fd, &conn);
    assert(cwist_error_is_ok(&err));
    while (server->count < RECV_MAX_REQS) {
        cwist_http_request *req = cwist_https_receive_request(conn);
        if (!req) break;
        int i = server->count++;
        snprintf(server->path[i], sizeof(server->path[i]), "%s",
                 req->path && req->path->data ? req->path->data : "");
        server->body_len[i] = req->body ? req->body->size : 0;
        if (server->body_len[i] > 0 && server->body_len[i] < sizeof(server->body[i]))
            memcpy(server->body[i], req->body->data, server->body_len[i]);
        cwist_http_request_destroy(req);
    }
    cwist_https_close_connection(conn);
    return NULL;
}

/* Send @p wire over TLS, half-close, and collect everything the server
 * writes back before it closes. */
static void run_https_recv_case(const char *wire, size_t wire_len, https_recv_server_ctx *server,
                                char *out, size_t out_cap) {
    cwist_https_context *ctx = NULL;
    cwist_error_t err = cwist_https_init_context(&ctx, TEST_CERT, TEST_KEY);
    assert(cwist_error_is_ok(&err));
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    memset(server, 0, sizeof(*server));
    server->fd = sv[0];
    server->ctx = ctx;
    pthread_t tid;
    assert(pthread_create(&tid, NULL, https_recv_server, server) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);
    assert(SSL_write(client, wire, (int)wire_len) == (int)wire_len);
    SSL_shutdown(client); /* close_notify: no more requests follow */

    size_t used = 0;
    int n;
    while (used + 1 < out_cap && (n = SSL_read(client, out + used, (int)(out_cap - 1 - used))) > 0)
        used += (size_t)n;
    out[used] = '\0';

    pthread_join(tid, NULL);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);
    cwist_https_destroy_context(ctx);
}

static void test_https_receive_leading_crlf(void) {
    printf("Testing HTTPS receiver with empty lines before the request-line...\n");
    https_recv_server_ctx server;
    char out[1024];

    static const char get[] = "\r\n\r\nGET /a HTTP/1.1\r\nHost: x\r\n\r\n";
    run_https_recv_case(get, sizeof(get) - 1, &server, out, sizeof(out));
    assert(server.count == 1);
    assert(strcmp(server.path[0], "/a") == 0);
    assert(server.body_len[0] == 0);

    /* Content-Length equals the header block length: the receiver must
     * wait for the real body, not take the header bytes as the body and
     * parse the trailing bytes as a second request. */
    static const char smuggle[] = "\r\n\r\nPOST /a HTTP/1.1\r\nHost: x\r\nContent-Length: 49\r\n\r\n"
                                  "GET /admin HTTP/1.1\r\nHost: internal\r\n\r\n";
    run_https_recv_case(smuggle, sizeof(smuggle) - 1, &server, out, sizeof(out));
    assert(server.count == 0);

    static const char post[] = "\r\n\r\nPOST /p HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello"
                               "GET /b HTTP/1.1\r\nHost: x\r\n\r\n";
    run_https_recv_case(post, sizeof(post) - 1, &server, out, sizeof(out));
    assert(server.count == 2);
    assert(strcmp(server.path[0], "/p") == 0);
    assert(server.body_len[0] == 5 && memcmp(server.body[0], "hello", 5) == 0);
    assert(strcmp(server.path[1], "/b") == 0);
    assert(server.body_len[1] == 0);
    printf("Passed HTTPS receiver with empty lines before the request-line.\n");
}

static void test_https_receive_pipelined_no_body(void) {
    printf("Testing HTTPS receiver keeps pipelined requests out of req->body...\n");
    https_recv_server_ctx server;
    char out[1024];
    static const char wire[] = "GET /a HTTP/1.1\r\nHost: x\r\n\r\n"
                               "GET /second HTTP/1.1\r\nHost: x\r\nCookie: sid=secret\r\n\r\n";
    run_https_recv_case(wire, sizeof(wire) - 1, &server, out, sizeof(out));
    assert(server.count == 2);
    assert(strcmp(server.path[0], "/a") == 0);
    assert(server.body_len[0] == 0);
    assert(strcmp(server.path[1], "/second") == 0);
    assert(server.body_len[1] == 0);
    printf("Passed HTTPS receiver keeps pipelined requests out of req->body.\n");
}

static void test_https_receive_parse_errors(void) {
    printf("Testing HTTPS receiver answers request parse errors...\n");
    static const struct {
        const char *wire;
        const char *status;
    } cases[] = {
        {"GET / HTTP/1.1\r\n\r\n", "HTTP/1.1 400 "},
        {"POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 999999999\r\n\r\n", "HTTP/1.1 413 "},
        {"POST / HTTP/1.1\r\nHost: x\r\nExpect: foo\r\nContent-Length: 1\r\n\r\nx",
         "HTTP/1.1 417 "},
        {"POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: gzip, chunked\r\n\r\n0\r\n\r\n",
         "HTTP/1.1 501 "},
        {"GET / HTTP/1.1\nHost: x\n\n", "HTTP/1.1 400 "},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        https_recv_server_ctx server;
        char out[1024];
        run_https_recv_case(cases[i].wire, strlen(cases[i].wire), &server, out, sizeof(out));
        assert(server.count == 0);
        assert(strncmp(out, cases[i].status, strlen(cases[i].status)) == 0);
        assert(strstr(out, "Connection: close\r\n") != NULL);
    }

    /* A header block larger than the read buffer gets 431. */
    size_t big_len = CWIST_HTTP_READ_BUFFER_SIZE + 64;
    char *big = malloc(big_len + 1);
    assert(big != NULL);
    int pre = snprintf(big, big_len + 1, "GET / HTTP/1.1\r\nHost: x\r\nX-Fill: ");
    memset(big + pre, 'a', big_len - (size_t)pre);
    big[big_len] = '\0';
    https_recv_server_ctx server;
    char out[1024];
    run_https_recv_case(big, big_len, &server, out, sizeof(out));
    free(big);
    assert(server.count == 0);
    assert(strncmp(out, "HTTP/1.1 431 ", 13) == 0);

    /* A request line larger than the read buffer gets 414 (#1674). */
    big = malloc(big_len + 1);
    assert(big != NULL);
    pre = snprintf(big, big_len + 1, "GET /?");
    memset(big + pre, 'a', big_len - (size_t)pre);
    big[big_len] = '\0';
    run_https_recv_case(big, big_len, &server, out, sizeof(out));
    free(big);
    assert(server.count == 0);
    assert(strncmp(out, "HTTP/1.1 414 ", 13) == 0);
    printf("Passed HTTPS receiver answers request parse errors.\n");
}

typedef struct https_expect_server_ctx {
    int fd;
    cwist_https_context *ctx;
    char body[16];
    size_t body_len;
} https_expect_server_ctx;

static void *https_expect_server(void *arg) {
    https_expect_server_ctx *server = arg;
    cwist_https_connection *conn = NULL;
    cwist_error_t err = cwist_https_accept(server->ctx, server->fd, &conn);
    assert(cwist_error_is_ok(&err));
    cwist_http_request *req = cwist_https_receive_request(conn);
    if (req) {
        server->body_len = req->body ? req->body->size : 0;
        if (server->body_len && server->body_len < sizeof(server->body))
            memcpy(server->body, req->body->data, server->body_len);
        cwist_http_request_destroy(req);
    }
    cwist_https_close_connection(conn);
    return NULL;
}

static void test_https_receive_expect_100_continue(void) {
    printf("Testing HTTPS receiver sends 100 Continue...\n");
    cwist_https_context *ctx = NULL;
    cwist_error_t err = cwist_https_init_context(&ctx, TEST_CERT, TEST_KEY);
    assert(cwist_error_is_ok(&err));
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    https_expect_server_ctx server = {.fd = sv[0], .ctx = ctx};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, https_expect_server, &server) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);
    static const char head[] =
        "POST /up HTTP/1.1\r\nHost: x\r\nExpect: 100-continue\r\nContent-Length: 5\r\n\r\n";
    assert(SSL_write(client, head, (int)sizeof(head) - 1) == (int)sizeof(head) - 1);

    /* The interim response must arrive before any body byte is sent. */
    static const char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
    char buf[64] = {0};
    size_t got = 0;
    while (got < sizeof(cont) - 1) {
        struct pollfd pfd = {.fd = sv[1], .events = POLLIN};
        if (SSL_pending(client) == 0) assert(poll(&pfd, 1, 2000) == 1);
        int n = SSL_read(client, buf + got, (int)(sizeof(cont) - 1 - got));
        assert(n > 0);
        got += (size_t)n;
    }
    assert(memcmp(buf, cont, sizeof(cont) - 1) == 0);

    assert(SSL_write(client, "hello", 5) == 5);
    SSL_shutdown(client);
    pthread_join(tid, NULL);
    assert(server.body_len == 5 && memcmp(server.body, "hello", 5) == 0);

    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);
    cwist_https_destroy_context(ctx);
    printf("Passed HTTPS receiver sends 100 Continue.\n");
}

#ifdef __linux__
static void https_hs_never_called(cwist_https_connection *conn, void *ctx) {
    (void)ctx;
    cwist_https_close_connection(conn);
    assert(false && "trickled handshake must not complete");
}

/* A client that keeps the handshake alive with one byte at a time must be
 * cut off by the total handshake budget, not kept alive forever. */
static void run_https_handshake_trickle(void) {
    setenv("CWIST_HTTPS_HANDSHAKE_MAX_MS", "1500", 1);
    cwist_https_context *ctx = NULL;
    cwist_error_t err = cwist_https_init_context(&ctx, TEST_CERT, TEST_KEY);
    assert(cwist_error_is_ok(&err));
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    cwist_https_dispatch(sv[0], ctx, https_hs_never_called, NULL);

    /* TLS record header announcing a 512-byte handshake record, then one
     * body byte every 200 ms. */
    static const unsigned char rec[] = {0x16, 0x03, 0x01, 0x02, 0x00, 0x01};
    assert(write(sv[1], rec, sizeof(rec)) == (ssize_t)sizeof(rec));
    uint64_t started = https_test_now_ms();
    bool closed = false;
    while (https_test_now_ms() - started < 6000) {
        struct pollfd pfd = {.fd = sv[1], .events = POLLIN};
        if (poll(&pfd, 1, 200) > 0) {
            char c;
            ssize_t n = recv(sv[1], &c, 1, MSG_DONTWAIT);
            if (n <= 0) {
                closed = true;
                break;
            }
        }
        unsigned char zero = 0;
        if (send(sv[1], &zero, 1, MSG_NOSIGNAL) != 1) {
            closed = true;
            break;
        }
    }
    uint64_t elapsed = https_test_now_ms() - started;
    assert(closed);
    assert(elapsed >= 1000 && elapsed < 4000);
    close(sv[1]);
}

static void test_https_handshake_total_deadline(void) {
    printf("Testing TLS handshake total deadline against a trickling client...\n");
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        run_https_handshake_trickle();
        _exit(0);
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    printf("Passed TLS handshake total deadline against a trickling client.\n");
}
#endif

#ifndef CWIST_TLS_MBEDTLS
/* Runs one TLS handshake that offers ECH from @p ech_list and returns whether
 * it completed with ECH accepted. */
static bool ech_handshake_accepted(cwist_https_context *ctx, const uint8_t *ech_list,
                                   size_t ech_list_len) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    alpn_server_ctx srv = {.fd = sv[0], .ctx = ctx, .protocol = CWIST_HTTPS_PROTOCOL_NONE};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, alpn_server_thread, &srv) == 0);

    SSL_CTX *cctx = SSL_CTX_new(TLS_client_method());
    assert(cctx != NULL);
    SSL_CTX_set_verify(cctx, SSL_VERIFY_NONE, NULL);
    SSL *cli = SSL_new(cctx);
    assert(cli != NULL);
    assert(SSL_set_tlsext_host_name(cli, "secret.example.test") == 1);
    assert(SSL_set1_ech_config_list(cli, ech_list, ech_list_len) == 1);
    assert(SSL_set_fd(cli, sv[1]) == 1);
    bool accepted = SSL_connect(cli) == 1 && SSL_ech_accepted(cli) == 1;
    if (accepted) SSL_shutdown(cli);
    SSL_free(cli);
    SSL_CTX_free(cctx);
    close(sv[1]);
    pthread_join(tid, NULL);
    accepted = accepted && cwist_error_is_ok(&srv.result);
    cwist_error_dispose(&srv.result);
    return accepted;
}
#endif

static bool mtls_handshake_ok(cwist_https_context *ctx, const char *sni_host,
                              const char *cli_crt, const char *cli_key) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    alpn_server_ctx srv = {.fd = sv[0], .ctx = ctx, .protocol = CWIST_HTTPS_PROTOCOL_NONE,
                           .result = make_error(CWIST_ERR_INT16)};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, alpn_server_thread, &srv) == 0);

    SSL_CTX *cctx = SSL_CTX_new(TLS_client_method());
    assert(cctx != NULL);
    SSL_CTX_set_verify(cctx, SSL_VERIFY_NONE, NULL);
    if (cli_crt && cli_key) {
        assert(SSL_CTX_use_certificate_chain_file(cctx, cli_crt) == 1);
        assert(SSL_CTX_use_PrivateKey_file(cctx, cli_key, SSL_FILETYPE_PEM) == 1);
    }
    SSL *cli = SSL_new(cctx);
    assert(cli != NULL);
    if (sni_host) {
        assert(SSL_set_tlsext_host_name(cli, sni_host) == 1);
    }
    assert(SSL_set_fd(cli, sv[1]) == 1);
    int c_rc = SSL_connect(cli);
    if (c_rc == 1) {
        /* In TLS 1.3 the client may see connect succeed before the server's
         * certificate alert arrives; read once to flush it. */
        char tmp[16];
        (void)SSL_read(cli, tmp, sizeof(tmp));
        SSL_shutdown(cli);
    }
    SSL_free(cli);
    SSL_CTX_free(cctx);
    close(sv[1]);
    pthread_join(tid, NULL);

    bool ok = cwist_error_is_ok(&srv.result);
    if (!ok) cwist_error_dispose(&srv.result);
    return ok;
}

static void test_https_sni_mtls_ocsp_stek_ech(void) {
    printf("Testing HTTPS SNI, mTLS, OCSP stapling, STEK rotation, and ECH...\n");

    /* 1. Invalid parameter checks for all new public APIs */
    {
        cwist_error_t e = cwist_https_add_sni_cert(NULL, "a.test", TEST_CERT, TEST_KEY);
        assert(!cwist_error_is_ok(&e));
        e = cwist_https_set_client_ca(NULL, TEST_CERT, true);
        assert(!cwist_error_is_ok(&e));
        const uint8_t dummy_ocsp[] = {0x30, 0x03, 0x0a, 0x01, 0x00};
        e = cwist_https_set_ocsp_response(NULL, dummy_ocsp, sizeof(dummy_ocsp));
        assert(!cwist_error_is_ok(&e));
        e = cwist_https_set_ticket_rotation_sec(NULL, 60);
        assert(!cwist_error_is_ok(&e));
        e = cwist_https_rotate_ticket_key(NULL);
        assert(!cwist_error_is_ok(&e));
    }

    cwist_https_context *ctx = NULL;
    cwist_error_t err = cwist_https_init_context(&ctx, TEST_CERT, TEST_KEY);
    assert(cwist_error_is_ok(&err));

    /* Invalid args on valid ctx */
    {
        cwist_error_t e = cwist_https_add_sni_cert(ctx, "", TEST_CERT, TEST_KEY);
        assert(!cwist_error_is_ok(&e));
        e = cwist_https_add_sni_cert(ctx, "bad.test", "/nonexistent/cert.pem", TEST_KEY);
        assert(!cwist_error_is_ok(&e));
        cwist_error_dispose(&e);
        e = cwist_https_set_client_ca(ctx, "/nonexistent/ca.pem", true);
        assert(!cwist_error_is_ok(&e));
        cwist_error_dispose(&e);
        const uint8_t dummy_ocsp[] = {0x30, 0x03, 0x0a, 0x01, 0x00};
        e = cwist_https_set_ocsp_response(ctx, NULL, 4);
        assert(!cwist_error_is_ok(&e));
        e = cwist_https_set_ocsp_response(ctx, dummy_ocsp, 0);
        assert(!cwist_error_is_ok(&e));
    }

    /* 2. OCSP stapling API */
    {
        static const uint8_t ocsp_der[] = {0x30, 0x06, 0x0a, 0x01, 0x00, 0x04, 0x01, 0x42};
        cwist_error_t e = cwist_https_set_ocsp_response(ctx, ocsp_der, sizeof(ocsp_der));
#ifdef CWIST_TLS_MBEDTLS
        assert(!cwist_error_is_ok(&e));
        assert(e.error.err_i16 == CWIST_FAILURE);
#else
        assert(cwist_error_is_ok(&e));
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        alpn_server_ctx srv = {.fd = sv[0], .ctx = ctx, .protocol = CWIST_HTTPS_PROTOCOL_NONE};
        pthread_t tid;
        assert(pthread_create(&tid, NULL, alpn_server_thread, &srv) == 0);

        SSL_CTX *cctx = SSL_CTX_new(TLS_client_method());
        assert(cctx != NULL);
        SSL_CTX_set_verify(cctx, SSL_VERIFY_NONE, NULL);
        SSL *cli = SSL_new(cctx);
        assert(cli != NULL);
        SSL_enable_ocsp_stapling(cli);
        assert(SSL_set_fd(cli, sv[1]) == 1);
        assert(SSL_connect(cli) == 1);

        const uint8_t *got_ocsp = NULL;
        size_t got_len = 0;
        SSL_get0_ocsp_response(cli, &got_ocsp, &got_len);
        assert(got_len == sizeof(ocsp_der));
        assert(memcmp(got_ocsp, ocsp_der, sizeof(ocsp_der)) == 0);

        SSL_shutdown(cli);
        SSL_free(cli);
        SSL_CTX_free(cctx);
        close(sv[1]);
        pthread_join(tid, NULL);

        /* Clear OCSP stapled response */
        e = cwist_https_set_ocsp_response(ctx, NULL, 0);
        assert(cwist_error_is_ok(&e));
#endif
    }

    /* 3. STEK rotation API (interval config + immediate rotation + resumption) */
    {
        cwist_error_t e = cwist_https_set_ticket_rotation_sec(ctx, 1800);
        assert(cwist_error_is_ok(&e));
        e = cwist_https_rotate_ticket_key(ctx);
        assert(cwist_error_is_ok(&e));

#ifndef CWIST_TLS_MBEDTLS
        /* Verify TLS 1.2 session ticket resumes across 1 rotation and expires
         * once evicted from the 3-key ring. */
        SSL_CTX *cctx = SSL_CTX_new(TLS_client_method());
        assert(cctx != NULL);
        SSL_CTX_set_verify(cctx, SSL_VERIFY_NONE, NULL);
        assert(SSL_CTX_set_max_proto_version(cctx, TLS1_2_VERSION) == 1);

        /* Handshake 1: obtain ticket under current key */
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        alpn_server_ctx srv = {.fd = sv[0], .ctx = ctx, .protocol = CWIST_HTTPS_PROTOCOL_NONE};
        pthread_t tid;
        assert(pthread_create(&tid, NULL, alpn_server_thread, &srv) == 0);
        SSL *cli = SSL_new(cctx);
        assert(cli != NULL);
        assert(SSL_set_fd(cli, sv[1]) == 1);
        assert(SSL_connect(cli) == 1);
        SSL_SESSION *sess = SSL_get1_session(cli);
        assert(sess != NULL);
        SSL_shutdown(cli);
        SSL_free(cli);
        close(sv[1]);
        pthread_join(tid, NULL);

        /* Rotate once: previous key stays in ring -> resumption must succeed */
        e = cwist_https_rotate_ticket_key(ctx);
        assert(cwist_error_is_ok(&e));

        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        srv.fd = sv[0];
        assert(pthread_create(&tid, NULL, alpn_server_thread, &srv) == 0);
        cli = SSL_new(cctx);
        assert(cli != NULL);
        assert(SSL_set_session(cli, sess) == 1);
        assert(SSL_set_fd(cli, sv[1]) == 1);
        assert(SSL_connect(cli) == 1);
        assert(SSL_session_reused(cli) == 1);
        SSL_shutdown(cli);
        SSL_free(cli);
        close(sv[1]);
        pthread_join(tid, NULL);

        /* Rotate 3 more times to evict original key -> full handshake fallback */
        e = cwist_https_rotate_ticket_key(ctx);
        assert(cwist_error_is_ok(&e));
        e = cwist_https_rotate_ticket_key(ctx);
        assert(cwist_error_is_ok(&e));
        e = cwist_https_rotate_ticket_key(ctx);
        assert(cwist_error_is_ok(&e));

        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        srv.fd = sv[0];
        assert(pthread_create(&tid, NULL, alpn_server_thread, &srv) == 0);
        cli = SSL_new(cctx);
        assert(cli != NULL);
        assert(SSL_set_session(cli, sess) == 1);
        assert(SSL_set_fd(cli, sv[1]) == 1);
        assert(SSL_connect(cli) == 1);
        assert(SSL_session_reused(cli) == 0);
        SSL_shutdown(cli);
        SSL_free(cli);
        close(sv[1]);
        pthread_join(tid, NULL);

        SSL_SESSION_free(sess);
        SSL_CTX_free(cctx);
#endif
    }

    cwist_https_destroy_context(ctx);

    /* 4. SNI multi-cert + server-side mTLS with generated certs */
    if (system("command -v openssl >/dev/null 2>&1") == 0) {
        char tmpl[] = "/tmp/cwist_tls_feat_XXXXXX";
        char *dir = mkdtemp(tmpl);
        assert(dir != NULL);

        char sni_crt[PATH_MAX], sni_key[PATH_MAX];
        char wild_crt[PATH_MAX], wild_key[PATH_MAX];
        char ca_crt[PATH_MAX], ca_key[PATH_MAX];
        char cli_crt[PATH_MAX], cli_key[PATH_MAX], cli_csr[PATH_MAX];
        snprintf(sni_crt, sizeof(sni_crt), "%s/sni.crt", dir);
        snprintf(sni_key, sizeof(sni_key), "%s/sni.key", dir);
        snprintf(wild_crt, sizeof(wild_crt), "%s/wild.crt", dir);
        snprintf(wild_key, sizeof(wild_key), "%s/wild.key", dir);
        snprintf(ca_crt, sizeof(ca_crt), "%s/ca.crt", dir);
        snprintf(ca_key, sizeof(ca_key), "%s/ca.key", dir);
        snprintf(cli_crt, sizeof(cli_crt), "%s/client.crt", dir);
        snprintf(cli_key, sizeof(cli_key), "%s/client.key", dir);
        snprintf(cli_csr, sizeof(cli_csr), "%s/client.csr", dir);

        char cmd[32768];
        snprintf(cmd, sizeof(cmd),
                 "openssl req -x509 -newkey rsa:2048 -nodes -keyout %s -out %s -days 1 -subj /CN=sni.example.test >/dev/null 2>&1",
                 sni_key, sni_crt);
        assert(system(cmd) == 0);
        snprintf(cmd, sizeof(cmd),
                 "openssl req -x509 -newkey rsa:2048 -nodes -keyout %s -out %s -days 1 -subj /CN=wild.example.test >/dev/null 2>&1",
                 wild_key, wild_crt);
        assert(system(cmd) == 0);
        snprintf(cmd, sizeof(cmd),
                 "openssl req -x509 -newkey rsa:2048 -nodes -keyout %s -out %s -days 1 -subj /CN=CWIST-Client-CA -addext basicConstraints=critical,CA:TRUE >/dev/null 2>&1",
                 ca_key, ca_crt);
        assert(system(cmd) == 0);
        snprintf(cmd, sizeof(cmd),
                 "openssl req -newkey rsa:2048 -nodes -keyout %s -out %s -subj /CN=cwist-client >/dev/null 2>&1 && "
                 "openssl x509 -req -in %s -CA %s -CAkey %s -CAcreateserial -out %s -days 1 >/dev/null 2>&1",
                 cli_key, cli_csr, cli_csr, ca_crt, ca_key, cli_crt);
        assert(system(cmd) == 0);

        /* SNI test */
        cwist_https_context *sni_ctx = NULL;
        err = cwist_https_init_context(&sni_ctx, TEST_CERT, TEST_KEY);
        assert(cwist_error_is_ok(&err));
        err = cwist_https_add_sni_cert(sni_ctx, "sni.example.test", wild_crt, wild_key);
        assert(cwist_error_is_ok(&err));
        err = cwist_https_add_sni_cert(sni_ctx, "*.wild.test", wild_crt, wild_key);
        assert(cwist_error_is_ok(&err));
        /* Also matches sni.example.test, where the exact name must win. */
        err = cwist_https_add_sni_cert(sni_ctx, "*.example.test", wild_crt, wild_key);
        assert(cwist_error_is_ok(&err));
        /* Replacing an existing SNI hostname, in any case, must serve the new
         * certificate. */
        err = cwist_https_add_sni_cert(sni_ctx, "SNI.Example.Test", sni_crt, sni_key);
        assert(cwist_error_is_ok(&err));

        /* Exact SNI match: the replacement certificate */
        {
            int sv[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
            alpn_server_ctx srv = {.fd = sv[0], .ctx = sni_ctx, .protocol = CWIST_HTTPS_PROTOCOL_NONE};
            pthread_t tid;
            assert(pthread_create(&tid, NULL, alpn_server_thread, &srv) == 0);

            SSL_CTX *cctx = SSL_CTX_new(TLS_client_method());
            assert(cctx != NULL);
            SSL_CTX_set_verify(cctx, SSL_VERIFY_NONE, NULL);
            SSL *cli = SSL_new(cctx);
            assert(cli != NULL);
            assert(SSL_set_tlsext_host_name(cli, "sni.example.test") == 1);
            assert(SSL_set_fd(cli, sv[1]) == 1);
            assert(SSL_connect(cli) == 1);
#ifndef CWIST_TLS_MBEDTLS
            X509 *peer = SSL_get_peer_certificate(cli);
            assert(peer != NULL);
            char cn[128] = {0};
            X509_NAME_get_text_by_NID(X509_get_subject_name(peer), NID_commonName, cn, sizeof(cn));
            assert(strcmp(cn, "sni.example.test") == 0);
            X509_free(peer);
#endif
            SSL_shutdown(cli);
            SSL_free(cli);
            SSL_CTX_free(cctx);
            close(sv[1]);
            pthread_join(tid, NULL);
            assert(cwist_error_is_ok(&srv.result));
        }

        /* Wildcard SNI match */
        {
            int sv[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
            alpn_server_ctx srv = {.fd = sv[0], .ctx = sni_ctx, .protocol = CWIST_HTTPS_PROTOCOL_NONE};
            pthread_t tid;
            assert(pthread_create(&tid, NULL, alpn_server_thread, &srv) == 0);

            SSL_CTX *cctx = SSL_CTX_new(TLS_client_method());
            assert(cctx != NULL);
            SSL_CTX_set_verify(cctx, SSL_VERIFY_NONE, NULL);
            SSL *cli = SSL_new(cctx);
            assert(cli != NULL);
            assert(SSL_set_tlsext_host_name(cli, "api.wild.test") == 1);
            assert(SSL_set_fd(cli, sv[1]) == 1);
            assert(SSL_connect(cli) == 1);
#ifndef CWIST_TLS_MBEDTLS
            X509 *peer = SSL_get_peer_certificate(cli);
            assert(peer != NULL);
            char cn[128] = {0};
            X509_NAME_get_text_by_NID(X509_get_subject_name(peer), NID_commonName, cn, sizeof(cn));
            assert(strcmp(cn, "wild.example.test") == 0);
            X509_free(peer);
#endif
            SSL_shutdown(cli);
            SSL_free(cli);
            SSL_CTX_free(cctx);
            close(sv[1]);
            pthread_join(tid, NULL);
            assert(cwist_error_is_ok(&srv.result));
        }
        cwist_https_destroy_context(sni_ctx);

        /* Server-side mTLS test: require_client_cert = true */
        {
            cwist_https_context *mtls_ctx = NULL;
            err = cwist_https_init_context(&mtls_ctx, TEST_CERT, TEST_KEY);
            assert(cwist_error_is_ok(&err));
            err = cwist_https_set_client_ca(mtls_ctx, ca_crt, true);
            assert(cwist_error_is_ok(&err));

            /* Client WITHOUT certificate must be rejected */
            int sv[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
            alpn_server_ctx srv = {.fd = sv[0], .ctx = mtls_ctx, .protocol = CWIST_HTTPS_PROTOCOL_NONE};
            pthread_t tid;
            assert(pthread_create(&tid, NULL, alpn_server_thread, &srv) == 0);

            SSL_CTX *cctx = SSL_CTX_new(TLS_client_method());
            assert(cctx != NULL);
            SSL_CTX_set_verify(cctx, SSL_VERIFY_NONE, NULL);
            SSL *cli = SSL_new(cctx);
            assert(cli != NULL);
            assert(SSL_set_fd(cli, sv[1]) == 1);
            int c_rc = SSL_connect(cli);
            /* In TLS 1.3 the client may see connect succeed before server alert;
             * read once to flush the alert and ensure server rejected it. */
            if (c_rc == 1) {
                char tmp[16];
                (void)SSL_read(cli, tmp, sizeof(tmp));
            }
            SSL_free(cli);
            SSL_CTX_free(cctx);
            close(sv[1]);
            pthread_join(tid, NULL);
            assert(!cwist_error_is_ok(&srv.result));
            cwist_error_dispose(&srv.result);

            /* Client WITH valid CA-signed certificate must succeed */
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
            srv.fd = sv[0];
            srv.result = make_error(CWIST_ERR_INT16);
            assert(pthread_create(&tid, NULL, alpn_server_thread, &srv) == 0);

            cctx = SSL_CTX_new(TLS_client_method());
            assert(cctx != NULL);
            SSL_CTX_set_verify(cctx, SSL_VERIFY_NONE, NULL);
            assert(SSL_CTX_use_certificate_chain_file(cctx, cli_crt) == 1);
            assert(SSL_CTX_use_PrivateKey_file(cctx, cli_key, SSL_FILETYPE_PEM) == 1);
            cli = SSL_new(cctx);
            assert(cli != NULL);
            assert(SSL_set_fd(cli, sv[1]) == 1);
            assert(SSL_connect(cli) == 1);
            SSL_shutdown(cli);
            SSL_free(cli);
            SSL_CTX_free(cctx);
            close(sv[1]);
            pthread_join(tid, NULL);
            assert(cwist_error_is_ok(&srv.result));

            /* Optional client cert: client without cert succeeds */
            err = cwist_https_set_client_ca(mtls_ctx, ca_crt, false);
            assert(cwist_error_is_ok(&err));
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
            srv.fd = sv[0];
            srv.result = make_error(CWIST_ERR_INT16);
            assert(pthread_create(&tid, NULL, alpn_server_thread, &srv) == 0);
            cctx = SSL_CTX_new(TLS_client_method());
            assert(cctx != NULL);
            SSL_CTX_set_verify(cctx, SSL_VERIFY_NONE, NULL);
            cli = SSL_new(cctx);
            assert(cli != NULL);
            assert(SSL_set_fd(cli, sv[1]) == 1);
            assert(SSL_connect(cli) == 1);
            SSL_shutdown(cli);
            SSL_free(cli);
            SSL_CTX_free(cctx);
            close(sv[1]);
            pthread_join(tid, NULL);
            assert(cwist_error_is_ok(&srv.result));

            cwist_https_destroy_context(mtls_ctx);
        }

        /* Client CA rotation must atomically replace (not append) the CA store
         * on both the main SSL_CTX and all SNI SSL_CTXs, and leave all live
         * contexts untouched on failure (#1987). */
        {
            char ca2_crt[PATH_MAX], ca2_key[PATH_MAX];
            char cli2_crt[PATH_MAX], cli2_key[PATH_MAX], cli2_csr[PATH_MAX];
            char tmp_sni_crt[PATH_MAX], tmp_sni_key[PATH_MAX];
            snprintf(ca2_crt, sizeof(ca2_crt), "%s/ca2.crt", dir);
            snprintf(ca2_key, sizeof(ca2_key), "%s/ca2.key", dir);
            snprintf(cli2_crt, sizeof(cli2_crt), "%s/client2.crt", dir);
            snprintf(cli2_key, sizeof(cli2_key), "%s/client2.key", dir);
            snprintf(cli2_csr, sizeof(cli2_csr), "%s/client2.csr", dir);
            snprintf(tmp_sni_crt, sizeof(tmp_sni_crt), "%s/tmp_sni.crt", dir);
            snprintf(tmp_sni_key, sizeof(tmp_sni_key), "%s/tmp_sni.key", dir);

            snprintf(cmd, sizeof(cmd),
                     "openssl req -x509 -newkey rsa:2048 -nodes -keyout %s -out %s -days 1 -subj /CN=CWIST-Client-CA-2 -addext basicConstraints=critical,CA:TRUE >/dev/null 2>&1",
                     ca2_key, ca2_crt);
            assert(system(cmd) == 0);
            snprintf(cmd, sizeof(cmd),
                     "openssl req -newkey rsa:2048 -nodes -keyout %s -out %s -subj /CN=cwist-client-2 >/dev/null 2>&1 && "
                     "openssl x509 -req -in %s -CA %s -CAkey %s -CAcreateserial -out %s -days 1 >/dev/null 2>&1",
                     cli2_key, cli2_csr, cli2_csr, ca2_crt, ca2_key, cli2_crt);
            assert(system(cmd) == 0);
            snprintf(cmd, sizeof(cmd),
                     "openssl req -x509 -newkey rsa:2048 -nodes -keyout %s -out %s -days 1 -subj /CN=broken.example.test >/dev/null 2>&1",
                     tmp_sni_key, tmp_sni_crt);
            assert(system(cmd) == 0);

            cwist_https_context *rot_ctx = NULL;
            err = cwist_https_init_context(&rot_ctx, TEST_CERT, TEST_KEY);
            assert(cwist_error_is_ok(&err));
            err = cwist_https_add_sni_cert(rot_ctx, "sni.example.test", sni_crt, sni_key);
            assert(cwist_error_is_ok(&err));

            /* Install CA1 */
            err = cwist_https_set_client_ca(rot_ctx, ca_crt, true);
            assert(cwist_error_is_ok(&err));
            assert(mtls_handshake_ok(rot_ctx, NULL, cli_crt, cli_key));
            assert(!mtls_handshake_ok(rot_ctx, NULL, cli2_crt, cli2_key));
            assert(mtls_handshake_ok(rot_ctx, "sni.example.test", cli_crt, cli_key));
            assert(!mtls_handshake_ok(rot_ctx, "sni.example.test", cli2_crt, cli2_key));

            /* Failed rotation to nonexistent CA leaves CA1 active on main & SNI */
            err = cwist_https_set_client_ca(rot_ctx, "/nonexistent/ca2.pem", true);
            assert(!cwist_error_is_ok(&err));
            cwist_error_dispose(&err);
            assert(mtls_handshake_ok(rot_ctx, NULL, cli_crt, cli_key));
            assert(!mtls_handshake_ok(rot_ctx, NULL, cli2_crt, cli2_key));
            assert(mtls_handshake_ok(rot_ctx, "sni.example.test", cli_crt, cli_key));
            assert(!mtls_handshake_ok(rot_ctx, "sni.example.test", cli2_crt, cli2_key));

            /* Rotate to CA2: old CA1 must be rejected, new CA2 accepted (main & SNI) */
            err = cwist_https_set_client_ca(rot_ctx, ca2_crt, true);
            assert(cwist_error_is_ok(&err));
            assert(!mtls_handshake_ok(rot_ctx, NULL, cli_crt, cli_key));
            assert(mtls_handshake_ok(rot_ctx, NULL, cli2_crt, cli2_key));
            assert(!mtls_handshake_ok(rot_ctx, "sni.example.test", cli_crt, cli_key));
            assert(mtls_handshake_ok(rot_ctx, "sni.example.test", cli2_crt, cli2_key));

            /* Failed SNI rebuild must propagate error and leave CA2 active everywhere */
            err = cwist_https_add_sni_cert(rot_ctx, "broken.example.test", tmp_sni_crt, tmp_sni_key);
            assert(cwist_error_is_ok(&err));
            assert(unlink(tmp_sni_key) == 0);
            err = cwist_https_set_client_ca(rot_ctx, ca_crt, true);
            assert(!cwist_error_is_ok(&err));
            cwist_error_dispose(&err);
            assert(!mtls_handshake_ok(rot_ctx, NULL, cli_crt, cli_key));
            assert(mtls_handshake_ok(rot_ctx, NULL, cli2_crt, cli2_key));
            assert(!mtls_handshake_ok(rot_ctx, "sni.example.test", cli_crt, cli_key));
            assert(mtls_handshake_ok(rot_ctx, "sni.example.test", cli2_crt, cli2_key));

            cwist_https_destroy_context(rot_ctx);
        }

#ifndef CWIST_TLS_MBEDTLS
        /* 5. ECH real key + ECHConfig loading & TLS 1.3 ECH handshake */
        {
            EVP_HPKE_KEY hpke_key;
            EVP_HPKE_KEY_zero(&hpke_key);
            assert(EVP_HPKE_KEY_generate(&hpke_key, EVP_hpke_x25519_hkdf_sha256()) == 1);

            uint8_t priv_raw[EVP_HPKE_MAX_PRIVATE_KEY_LENGTH];
            size_t priv_len = 0;
            assert(EVP_HPKE_KEY_private_key(&hpke_key, priv_raw, &priv_len, sizeof(priv_raw)) == 1);

            uint8_t *ech_cfg = NULL;
            size_t ech_cfg_len = 0;
            assert(SSL_marshal_ech_config(&ech_cfg, &ech_cfg_len, 1, &hpke_key,
                                          "public.example.test", 64) == 1);
            EVP_HPKE_KEY_cleanup(&hpke_key);

            char ech_key_path[PATH_MAX], ech_cfg_path[PATH_MAX];
            snprintf(ech_key_path, sizeof(ech_key_path), "%s/ech.key", dir);
            snprintf(ech_cfg_path, sizeof(ech_cfg_path), "%s/config.ech", dir);

            FILE *fp = fopen(ech_key_path, "wb");
            assert(fp != NULL);
            assert(fwrite(priv_raw, 1, priv_len, fp) == priv_len);
            fclose(fp);

            fp = fopen(ech_cfg_path, "wb");
            assert(fp != NULL);
            assert(fwrite(ech_cfg, 1, ech_cfg_len, fp) == ech_cfg_len);
            fclose(fp);

            cwist_app *app = cwist_app_create();
            assert(app != NULL);
            err = cwist_app_use_https(app, TEST_CERT, TEST_KEY);
            assert(cwist_error_is_ok(&err));

            /* Path traversal must be rejected */
            cwist_error_t bad = cwist_app_use_ech(app, "../etc/passwd", ech_cfg_path);
            assert(!cwist_error_is_ok(&bad));

            /* Load from directory containing config.ech */
            err = cwist_app_use_ech(app, ech_key_path, dir);
            assert(cwist_error_is_ok(&err));

            /* Build ECHConfigList (2-byte length prefix + ECHConfig) for client */
            uint8_t *ech_list = malloc(ech_cfg_len + 2);
            assert(ech_list != NULL);
            ech_list[0] = (uint8_t)((ech_cfg_len >> 8) & 0xff);
            ech_list[1] = (uint8_t)(ech_cfg_len & 0xff);
            memcpy(ech_list + 2, ech_cfg, ech_cfg_len);
            OPENSSL_free(ech_cfg);

            assert(ech_handshake_accepted(app->ssl_ctx, ech_list, ech_cfg_len + 2));

            /* A certificate reload replaces the SSL_CTX: ECH must stay on. */
            SSL_CTX *before_reload = app->ssl_ctx->ctx;
            err = cwist_app_reload_tls(app, TEST_CERT, TEST_KEY);
            assert(cwist_error_is_ok(&err));
            assert(app->ssl_ctx->ctx != before_reload);
            assert(ech_handshake_accepted(app->ssl_ctx, ech_list, ech_cfg_len + 2));

            /* So must a second reload, and a reload that fails. */
            err = cwist_app_reload_tls(app, TEST_CERT, TEST_KEY);
            assert(cwist_error_is_ok(&err));
            err = cwist_app_reload_tls(app, "/nonexistent/cert.pem", TEST_KEY);
            assert(!cwist_error_is_ok(&err));
            cwist_error_dispose(&err);
            assert(ech_handshake_accepted(app->ssl_ctx, ech_list, ech_cfg_len + 2));

            free(ech_list);
            cwist_app_destroy(app);
        }
#endif

        snprintf(cmd, sizeof(cmd), "rm -rf -- %s", dir);
        assert(system(cmd) == 0);
    }

    printf("Passed HTTPS SNI, mTLS, OCSP stapling, STEK rotation, and ECH.\n");
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
#ifdef __linux__
    /* Fork first, before any test has started pool or shepherd threads in
     * this process: TSan kills a child that creates threads when the parent
     * was multi-threaded at fork time. It also runs before any dispatch so
     * the child's CWIST_HTTPS_HANDSHAKE_MAX_MS is the first reader of
     * https_hs_total_budget_ms()'s process-wide cache. */
    test_https_handshake_total_deadline();
#endif
    test_internal_buffer_growth();
    test_https_defaults();
    test_https_alpn_negotiates_h2_and_http11_fallback();
    test_app_http2_toggle_rebuilds_context();
#ifdef CWIST_TLS_MBEDTLS
    /* AIA intermediate autoload is a BoringSSL-only feature (no-op stub on
     * the mbedTLS backend; see docs/performance/tls-backends.md). */
    printf("Skipping HTTPS AIA intermediate autoload on CWIST_TLS=mbedtls.\n");
#else
    test_https_autoloads_aia_intermediate();
#endif
    test_https_write_deadlines();
    test_https_no_content_response();
    test_https_send_after_pool_stop();
    test_https_async_defer();
    test_https_async_defer_completes_before_ack();

    /* The HTTP/1-over-TLS receiver cases write interim and error responses,
     * which primes cwist_https_write_timeout_ms()'s process-wide env cache.
     * They run after the forked write-deadline cases so each of those still
     * sees the CWIST_HTTPS_WRITE_TIMEOUT_MS value it sets. */
    test_https_receive_leading_crlf();
    test_https_receive_pipelined_no_body();
    test_https_receive_parse_errors();
    test_https_receive_expect_100_continue();
    test_https_sni_mtls_ocsp_stek_ech();
    printf("All HTTPS tests passed!\n");
    return 0;
}
