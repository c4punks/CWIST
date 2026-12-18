/**
 * @file test_http3_version_rollback.c
 * @brief One forged packet in another QUIC version must not break an HTTP/3
 *        client handshake (#1652).
 *
 * The client offers QUIC v1 and v2 and follows one version switch by the
 * server (RFC 9368). The server here speaks only the version of its first
 * answer. A relay between the two sends the client, right after the server's
 * first datagram, a packet in the other version that does not decrypt. The
 * client must go back to the server's version and finish the handshake.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <cwist/net/http/http3.h>
#include <cwist/net/http/http3_client.h>
#include <lsquic.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef CWIST_TEST_WRAP
#define QUIC_V1 0x00000001u
#define QUIC_V2 0x6b3343cfu

/* Keep the server on QUIC v1. */
lsquic_engine_t *__real_lsquic_engine_new(unsigned flags, const struct lsquic_engine_api *api);
lsquic_engine_t *__wrap_lsquic_engine_new(unsigned flags, const struct lsquic_engine_api *api) {
    if (!(flags & LSENG_SERVER)) return __real_lsquic_engine_new(flags, api);
    struct lsquic_engine_settings settings = *api->ea_settings;
    struct lsquic_engine_api v1 = *api;
    settings.es_versions = 1u << LSQVER_I001;
    v1.ea_settings = &settings;
    return __real_lsquic_engine_new(flags, &v1);
}

typedef struct {
    int front, back; /* sockets towards the client and the server */
    bool forge;
    atomic_int forged, stop;
} relay_t;

static uint32_t version_of(const unsigned char *p) {
    return (uint32_t)p[1] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 8 | p[4];
}

static void *relay_thread(void *arg) {
    relay_t *r = arg;
    struct sockaddr_in client;
    socklen_t len = 0;
    unsigned char buf[65536];
    while (!atomic_load(&r->stop)) {
        struct pollfd fds[2] = {{.fd = r->front, .events = POLLIN},
                                {.fd = r->back, .events = POLLIN}};
        if (poll(fds, 2, 50) <= 0) continue;
        if (fds[0].revents & POLLIN) {
            len = sizeof(client);
            ssize_t n = recvfrom(r->front, buf, sizeof(buf), 0, (struct sockaddr *)&client, &len);
            if (n > 0) (void)!send(r->back, buf, (size_t)n, 0);
        }
        if ((fds[1].revents & POLLIN) && len > 0) {
            /* One datagram at a time, so that the forged packet comes between
             * the server's first and second. */
            ssize_t n = recv(r->back, buf, sizeof(buf), 0);
            if (n <= 0) continue;
            (void)!sendto(r->front, buf, (size_t)n, 0, (struct sockaddr *)&client, len);
            if (r->forge && !atomic_load(&r->forged) && n > 64 && (buf[0] & 0x80) &&
                version_of(buf) == QUIC_V1) {
                /* A v2 Handshake packet (type 3) with the same connection IDs
                 * and a payload that fails authentication. */
                size_t hdr = 5 + 1 + buf[5];
                hdr += 1 + buf[hdr];
                unsigned char fake[128];
                memset(fake, 0x5a, sizeof(fake));
                memcpy(fake, buf, hdr);
                fake[0] = 0xf0;
                fake[1] = QUIC_V2 >> 24;
                fake[2] = (QUIC_V2 >> 16) & 0xff;
                fake[3] = (QUIC_V2 >> 8) & 0xff;
                fake[4] = QUIC_V2 & 0xff;
                size_t rest = sizeof(fake) - hdr - 2;
                fake[hdr] = 0x40 | (unsigned char)(rest >> 8);
                fake[hdr + 1] = (unsigned char)rest;
                /* Count it only when it left: otherwise the run below
                 * would pass without the client seeing it (#1682). */
                if (sendto(r->front, fake, sizeof(fake), 0, (struct sockaddr *)&client, len) ==
                    (ssize_t)sizeof(fake))
                    atomic_store(&r->forged, 1);
            }
        }
    }
    return NULL;
}

static void handler(void *user, cwist_http_request *req, cwist_http_response *res) {
    (void)user;
    (void)req;
    res->status_code = CWIST_HTTP_OK;
    cwist_sstring_assign(res->body, "pong");
}

typedef struct {
    int fd;
    cwist_http3_context *ctx;
} server_t;

static void *server_thread(void *arg) {
    server_t *s = arg;
    cwist_http3_server_loop(s->fd, s->ctx, handler, NULL);
    return NULL;
}

static int udp_socket(struct sockaddr_in *addr) {
    socklen_t len = sizeof(*addr);
    memset(addr, 0, sizeof(*addr));
    addr->sin_family = AF_INET;
    addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0 || bind(fd, (struct sockaddr *)addr, len) != 0 ||
        getsockname(fd, (struct sockaddr *)addr, &len) != 0)
        return -1;
    return fd;
}

static int run(const struct sockaddr_in *server, bool forge) {
    struct sockaddr_in front, back;
    relay_t r = {.forge = forge};
    r.front = udp_socket(&front);
    r.back = udp_socket(&back);
    if (r.front < 0 || r.back < 0 ||
        connect(r.back, (const struct sockaddr *)server, sizeof(*server)) != 0)
        return 1;
    pthread_t tid;
    if (pthread_create(&tid, NULL, relay_thread, &r) != 0) {
        fprintf(stderr, "FAIL: relay thread\n");
        close(r.front);
        close(r.back);
        return 1;
    }

    cwist_http3_client *c = cwist_http3_client_create();
    cwist_http3_client_set_insecure(c, 1);
    cwist_http3_client_set_server(c, "127.0.0.1", ntohs(front.sin_port));
    cwist_http3_client_set_timeout_ms(c, 5000);
    cwist_http_response *res = NULL;
    cwist_error_t e = cwist_http3_client_request(c, "/", CWIST_HTTP_GET, NULL, NULL, 0, &res);
    bool ok = e.error.err_i16 == 0 && res && res->status_code == CWIST_HTTP_OK;
    if (res) cwist_http_response_destroy(res);
    cwist_http3_client_destroy(c);
    atomic_store(&r.stop, 1);
    pthread_join(tid, NULL);
    close(r.front);
    close(r.back);

    if (forge && !atomic_load(&r.forged)) {
        fprintf(stderr, "FAIL: the forged packet was not sent\n");
        return 1;
    }
    printf("%s: request %s the forged packet\n", ok ? "ok" : "FAIL", forge ? "with" : "without");
    return ok ? 0 : 1;
}

int main(void) {
    server_t srv = {0};
    struct sockaddr_in addr;
    if (cwist_http3_init_context_ephemeral(&srv.ctx).error.err_i16 != 0) return 1;
    srv.fd = udp_socket(&addr);
    if (srv.fd < 0) return 1;
    pthread_t tid;
    if (pthread_create(&tid, NULL, server_thread, &srv) != 0) {
        fprintf(stderr, "FAIL: server thread\n");
        return 1;
    }
    /* Wait until the loop runs, so that the stop below cannot come before
     * it sets running and leave pthread_join() waiting (#1682). */
    for (int i = 0; i < 500 && !__atomic_load_n(&srv.ctx->running, __ATOMIC_ACQUIRE); i++)
        usleep(10000);
    if (!__atomic_load_n(&srv.ctx->running, __ATOMIC_ACQUIRE)) {
        fprintf(stderr, "FAIL: the HTTP/3 server did not start\n");
        return 1;
    }

    int failures = run(&addr, false) + run(&addr, true);

    __atomic_store_n(&srv.ctx->running, 0, __ATOMIC_RELEASE);
    pthread_join(tid, NULL);
    close(srv.fd);
    cwist_http3_destroy_context(srv.ctx);
    return failures ? 1 : 0;
}
#else
int main(void) {
    printf("test_http3_version_rollback: skipped (linker has no --wrap)\n");
    return 0;
}
#endif
