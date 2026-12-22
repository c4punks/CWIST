#define _POSIX_C_SOURCE 200809L

#include <cwist/net/proxy/proxy.h>
#include <cwist/sys/app/shutdown.h>
#include "../src/net/proxy/transport_internal.h"

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static int upstream_tcp_fd;
static int upstream_udp_fd;
static uint16_t upstream_tcp_port;
static uint16_t upstream_udp_port;
static uint16_t proxy_tcp_port;
static uint16_t proxy_udp_port;
static int proxy_result;

static uint16_t socket_port(int fd) {
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    assert(getsockname(fd, (struct sockaddr *)&addr, &len) == 0);
    return ntohs(addr.sin_port);
}

static int loopback_socket(int type, uint16_t *port) {
    int fd = socket(AF_INET, type, 0);
    assert(fd >= 0);
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
        .sin_port = 0,
    };
    assert(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    *port = socket_port(fd);
    return fd;
}

static uint16_t unused_port(int type) {
    uint16_t port;
    int fd = loopback_socket(type, &port);
    close(fd);
    return port;
}

static void write_all(int fd, const void *data, size_t len) {
    const unsigned char *p = data;
    while (len) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        assert(n > 0);
        p += n;
        len -= (size_t)n;
    }
}

static void read_all(int fd, void *data, size_t len) {
    unsigned char *p = data;
    while (len) {
        ssize_t n = recv(fd, p, len, 0);
        if (n < 0 && errno == EINTR) continue;
        assert(n > 0);
        p += n;
        len -= (size_t)n;
    }
}

static void half_close_upstream(int fd);
static void full_duplex_upstream(int fd);

static void *tcp_upstream_run(void *arg) {
    (void)arg;
    static const char *requests[] = {"PING\r\n", "CONNECT {}\r\n", "version\r\n"};
    static const char *responses[] = {"+PONG\r\n", "INFO {\"server_id\":\"test\"}\r\n",
                                      "VERSION 1.6.0\r\n"};
    for (size_t i = 0; i < 3; i++) {
        int fd = accept(upstream_tcp_fd, NULL, NULL);
        assert(fd >= 0);
        char buf[128];
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        assert(n == (ssize_t)strlen(requests[i]));
        assert(memcmp(buf, requests[i], (size_t)n) == 0);
        write_all(fd, responses[i], strlen(responses[i]));
        close(fd);
    }
    half_close_upstream(accept(upstream_tcp_fd, NULL, NULL));
    full_duplex_upstream(accept(upstream_tcp_fd, NULL, NULL));
    close(upstream_tcp_fd);
    return NULL;
}

static void *udp_upstream_run(void *arg) {
    (void)arg;
    unsigned char buf[256];
    for (int i = 0; i < 3; i++) {
        struct sockaddr_storage peer;
        socklen_t peer_len = sizeof(peer);
        ssize_t n =
            recvfrom(upstream_udp_fd, buf, sizeof(buf), 0, (struct sockaddr *)&peer, &peer_len);
        assert(n >= 0);
        ssize_t sent = sendto(upstream_udp_fd, buf, (size_t)n, MSG_NOSIGNAL,
                              (struct sockaddr *)&peer, peer_len);
        assert(sent == n);
    }
    close(upstream_udp_fd);
    return NULL;
}

static void *proxy_run(void *arg) {
    (void)arg;
    proxy_result = cwist_proxy_listen();
    return NULL;
}

static int proxy_tcp_connect(void) {
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
        .sin_port = htons(proxy_tcp_port),
    };
    int fd = -1;
    for (int i = 0; i < 100; i++) {
        fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(fd >= 0);
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) return fd;
        close(fd);
        usleep(10000);
    }
    return -1;
}

static void tcp_exchange(const char *request, const char *response) {
    int fd = proxy_tcp_connect();
    assert(fd >= 0);
    struct timeval timeout = {.tv_sec = 2};
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    write_all(fd, request, strlen(request));
    assert(shutdown(fd, SHUT_WR) == 0);
    char buf[128];
    size_t response_len = strlen(response);
    read_all(fd, buf, response_len);
    assert(memcmp(buf, response, response_len) == 0);
    assert(recv(fd, buf, 1, 0) == 0);
    close(fd);
}

static void udp_exchange(int fd, const struct sockaddr_in *proxy_addr, const unsigned char *request,
                         size_t request_len) {
    unsigned char response[256];
    ssize_t sent = sendto(fd, request, request_len, MSG_NOSIGNAL,
                          (const struct sockaddr *)proxy_addr, sizeof(*proxy_addr));
    assert(sent == (ssize_t)request_len);
    ssize_t n = recv(fd, response, sizeof(response), 0);
    assert(n == (ssize_t)request_len);
    assert(memcmp(response, request, request_len) == 0);
}

static void half_close_upstream(int fd) {
    assert(fd >= 0);
    char buf[16];
    read_all(fd, buf, 5);
    assert(memcmp(buf, "first", 5) == 0);
    write_all(fd, "answer", 6);
    assert(shutdown(fd, SHUT_WR) == 0);
    read_all(fd, buf, 6);
    assert(memcmp(buf, "second", 6) == 0);
    close(fd);
}

static void test_upstream_half_close(void) {
    int fd = proxy_tcp_connect();
    assert(fd >= 0);
    write_all(fd, "first", 5);
    char answer[6];
    read_all(fd, answer, sizeof(answer));
    assert(memcmp(answer, "answer", sizeof(answer)) == 0);
    write_all(fd, "second", 6);
    assert(shutdown(fd, SHUT_WR) == 0);
    assert(recv(fd, answer, 1, 0) == 0);
    close(fd);
}

#define FULL_DUPLEX_BYTES (512 * 1024)

static void *full_duplex_upstream_writer(void *arg) {
    int fd = *(int *)arg;
    unsigned char *tx = malloc(FULL_DUPLEX_BYTES);
    assert(tx != NULL);
    for (size_t i = 0; i < FULL_DUPLEX_BYTES; i++) tx[i] = (unsigned char)((i * 7 + 3) & 0xff);
    write_all(fd, tx, FULL_DUPLEX_BYTES);
    assert(shutdown(fd, SHUT_WR) == 0);
    free(tx);
    return NULL;
}

/* #1868: upstream writes 512 KiB concurrently while draining 512 KiB from the
 * client, whereas the client writes all 512 KiB before reading. A blocking
 * send_all() relay deadlocks once the client's receive buffer fills up. */
static void full_duplex_upstream(int fd) {
    assert(fd >= 0);
    int buf_sz = 16384;
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));

    pthread_t writer;
    assert(pthread_create(&writer, NULL, full_duplex_upstream_writer, &fd) == 0);

    unsigned char *rx = malloc(FULL_DUPLEX_BYTES);
    assert(rx != NULL);
    read_all(fd, rx, FULL_DUPLEX_BYTES);
    for (size_t i = 0; i < FULL_DUPLEX_BYTES; i++) {
        assert(rx[i] == (unsigned char)((i * 13 + 5) & 0xff));
    }
    free(rx);
    assert(pthread_join(writer, NULL) == 0);
    close(fd);
}

static void test_tcp_full_duplex(void) {
    int fd = proxy_tcp_connect();
    assert(fd >= 0);
    int buf_sz = 16384;
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
    struct timeval timeout = {.tv_sec = 5};
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    assert(setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0);

    unsigned char *tx = malloc(FULL_DUPLEX_BYTES);
    unsigned char *rx = malloc(FULL_DUPLEX_BYTES);
    assert(tx != NULL && rx != NULL);
    for (size_t i = 0; i < FULL_DUPLEX_BYTES; i++) tx[i] = (unsigned char)((i * 13 + 5) & 0xff);

    /* Write entire 512 KiB before reading any upstream reply. */
    write_all(fd, tx, FULL_DUPLEX_BYTES);
    assert(shutdown(fd, SHUT_WR) == 0);
    read_all(fd, rx, FULL_DUPLEX_BYTES);
    for (size_t i = 0; i < FULL_DUPLEX_BYTES; i++) {
        assert(rx[i] == (unsigned char)((i * 7 + 3) & 0xff));
    }
    char eof = 0;
    assert(recv(fd, &eof, 1, 0) == 0);
    free(tx);
    free(rx);
    close(fd);
    puts("test_proxy_transport: TCP full-duplex non-blocking relay passed");
}

static void test_registration_validation(void) {
    cwist_proxy_reset();
    assert(cwist_proxy_tcp_forward(0, "127.0.0.1", 6379).error.err_i16 == -1);
    assert(cwist_proxy_tcp_forward(16379, NULL, 6379).error.err_i16 == -1);
    assert(cwist_proxy_tcp_forward(16379, "127.0.0.1", 0).error.err_i16 == -1);
    assert(cwist_proxy_udp_forward(0, "127.0.0.1", 53).error.err_i16 == -1);
    assert(cwist_proxy_udp_forward(10053, "", 53).error.err_i16 == -1);
    assert(cwist_proxy_tcp_forward(16379, "127.0.0.1", 6379).error.err_i16 == 0);
    assert(cwist_proxy_tcp_forward(16379, "127.0.0.1", 6379).error.err_i16 == -1);
    assert(cwist_proxy_udp_forward(16379, "127.0.0.1", 53).error.err_i16 == 0);
    cwist_proxy_reset();
}

#define EVICTION_CLIENTS 1025

static atomic_int eviction_response_sent;
static atomic_int eviction_requests_seen;

static void wait_eviction_requests(int expected) {
    for (int i = 0; i < 3000 && atomic_load(&eviction_requests_seen) < expected; i++) usleep(10000);
    assert(atomic_load(&eviction_requests_seen) == expected);
}

static void *udp_eviction_upstream_run(void *arg) {
    (void)arg;
    struct sockaddr_storage first_peer;
    socklen_t first_peer_len = 0;
    unsigned char byte;
    for (int i = 0; i < EVICTION_CLIENTS - 1; i++) {
        struct sockaddr_storage peer;
        socklen_t peer_len = sizeof(peer);
        ssize_t n = recvfrom(upstream_udp_fd, &byte, 1, 0, (struct sockaddr *)&peer, &peer_len);
        assert(n == 1);
        atomic_fetch_add(&eviction_requests_seen, 1);
        if (i == 0) {
            first_peer = peer;
            first_peer_len = peer_len;
        }
    }
    assert(sendto(upstream_udp_fd, &byte, 1, MSG_NOSIGNAL, (struct sockaddr *)&first_peer,
                  first_peer_len) == 1);
    atomic_store(&eviction_response_sent, 1);
    close(upstream_udp_fd);
    return NULL;
}

static void *udp_burst_upstream_run(void *arg) {
    (void)arg;
    struct sockaddr_storage first_peer;
    socklen_t first_peer_len = 0;
    unsigned char byte;
    for (int i = 0; i < EVICTION_CLIENTS + 1; i++) {
        struct sockaddr_storage peer;
        socklen_t peer_len = sizeof(peer);
        ssize_t n = recvfrom(upstream_udp_fd, &byte, 1, 0, (struct sockaddr *)&peer, &peer_len);
        assert(n == 1);
        if (i == 0) {
            first_peer = peer;
            first_peer_len = peer_len;
        }
    }
    for (int i = 0; i < 2; i++)
        assert(sendto(upstream_udp_fd, &byte, 1, MSG_NOSIGNAL, (struct sockaddr *)&first_peer,
                      first_peer_len) == 1);
    close(upstream_udp_fd);
    return NULL;
}

static void test_udp_burst_reactivation(void) {
    upstream_udp_fd = loopback_socket(SOCK_DGRAM, &upstream_udp_port);
    proxy_udp_port = unused_port(SOCK_DGRAM);
    pthread_t upstream;
    assert(pthread_create(&upstream, NULL, udp_burst_upstream_run, NULL) == 0);
    assert(cwist_proxy_udp_forward(proxy_udp_port, "127.0.0.1", upstream_udp_port).error.err_i16 ==
           0);
    cwist_shutdown_reset();
    pthread_t proxy;
    assert(pthread_create(&proxy, NULL, proxy_run, NULL) == 0);
    usleep(50000);

    struct sockaddr_in proxy_addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
        .sin_port = htons(proxy_udp_port),
    };
    int clients[EVICTION_CLIENTS];
    unsigned char request = 0x5a;
    uint16_t client_port;
    clients[0] = loopback_socket(SOCK_DGRAM, &client_port);
    assert(sendto(clients[0], &request, 1, MSG_NOSIGNAL, (struct sockaddr *)&proxy_addr,
                  sizeof(proxy_addr)) == 1);
    usleep(1000);
    for (int i = 1; i < EVICTION_CLIENTS - 1; i++) {
        clients[i] = loopback_socket(SOCK_DGRAM, &client_port);
        assert(sendto(clients[i], &request, 1, MSG_NOSIGNAL, (struct sockaddr *)&proxy_addr,
                      sizeof(proxy_addr)) == 1);
        usleep(1000);
    }
    assert(sendto(clients[0], &request, 1, MSG_NOSIGNAL, (struct sockaddr *)&proxy_addr,
                  sizeof(proxy_addr)) == 1);
    clients[EVICTION_CLIENTS - 1] = loopback_socket(SOCK_DGRAM, &client_port);
    assert(sendto(clients[EVICTION_CLIENTS - 1], &request, 1, MSG_NOSIGNAL,
                  (struct sockaddr *)&proxy_addr, sizeof(proxy_addr)) == 1);

    struct timeval timeout = {.tv_sec = 3};
    assert(setsockopt(clients[0], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    for (int i = 0; i < 2; i++) {
        unsigned char response = 0;
        assert(recv(clients[0], &response, 1, 0) == 1 && response == request);
    }
    for (int i = 0; i < EVICTION_CLIENTS; i++) close(clients[i]);
    assert(pthread_join(upstream, NULL) == 0);
    cwist_shutdown_request();
    assert(pthread_join(proxy, NULL) == 0);
    assert(proxy_result == 0);
    cwist_proxy_reset();
    cwist_shutdown_reset();
}

static void test_udp_eviction_overlap(void) {
    upstream_udp_fd = loopback_socket(SOCK_DGRAM, &upstream_udp_port);
    proxy_udp_port = unused_port(SOCK_DGRAM);
    atomic_store(&eviction_response_sent, 0);
    atomic_store(&eviction_requests_seen, 0);

    pthread_t upstream;
    assert(pthread_create(&upstream, NULL, udp_eviction_upstream_run, NULL) == 0);
    assert(cwist_proxy_udp_forward(proxy_udp_port, "127.0.0.1", upstream_udp_port).error.err_i16 ==
           0);
    cwist_shutdown_reset();
    pthread_t proxy;
    assert(pthread_create(&proxy, NULL, proxy_run, NULL) == 0);
    usleep(50000);

    struct sockaddr_in proxy_addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
        .sin_port = htons(proxy_udp_port),
    };
    int clients[EVICTION_CLIENTS];
    unsigned char request = 0x5a;
    for (int i = 0; i < EVICTION_CLIENTS - 1; i++) {
        uint16_t client_port;
        clients[i] = loopback_socket(SOCK_DGRAM, &client_port);
        assert(sendto(clients[i], &request, 1, MSG_NOSIGNAL, (struct sockaddr *)&proxy_addr,
                      sizeof(proxy_addr)) == 1);
        wait_eviction_requests(i + 1);
    }
    for (int i = 0; i < 3000 && !atomic_load(&eviction_response_sent); i++) usleep(10000);
    assert(atomic_load(&eviction_response_sent));

    uint16_t client_port;
    clients[EVICTION_CLIENTS - 1] = loopback_socket(SOCK_DGRAM, &client_port);
    assert(sendto(clients[EVICTION_CLIENTS - 1], &request, 1, MSG_NOSIGNAL,
                  (struct sockaddr *)&proxy_addr, sizeof(proxy_addr)) == 1);

    struct timeval timeout = {.tv_sec = 2};
    assert(setsockopt(clients[0], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    unsigned char response = 0;
    assert(recv(clients[0], &response, 1, 0) == 1);
    assert(response == request);

    for (int i = 0; i < EVICTION_CLIENTS; i++) close(clients[i]);
    assert(pthread_join(upstream, NULL) == 0);
    cwist_shutdown_request();
    assert(pthread_join(proxy, NULL) == 0);
    assert(proxy_result == 0);
    cwist_proxy_reset();
    cwist_shutdown_reset();
    puts("test_proxy_transport: UDP eviction with a pending upstream response passed");
}

static void *udp_dns_cache_upstream_run(void *arg) {
    int count = *(int *)arg;
    unsigned char buf[64];
    for (int i = 0; i < count; i++) {
        struct sockaddr_storage peer;
        socklen_t peer_len = sizeof(peer);
        ssize_t n =
            recvfrom(upstream_udp_fd, buf, sizeof(buf), 0, (struct sockaddr *)&peer, &peer_len);
        assert(n > 0);
        ssize_t sent = sendto(upstream_udp_fd, buf, (size_t)n, MSG_NOSIGNAL,
                              (struct sockaddr *)&peer, peer_len);
        assert(sent == n);
    }
    close(upstream_udp_fd);
    return NULL;
}

/* #1920: UDP listener must cache resolved upstream addresses instead of
 * calling blocking getaddrinfo() for every unseen client source port. */
static void test_udp_dns_cache(void) {
    int fd = socket(AF_INET6, SOCK_DGRAM, 0);
    assert(fd >= 0);
    int zero = 0;
    assert(setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(zero)) == 0);
    struct sockaddr_in6 bind_addr;
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin6_family = AF_INET6;
    bind_addr.sin6_addr = in6addr_any;
    bind_addr.sin6_port = 0;
    assert(bind(fd, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) == 0);
    socklen_t blen = sizeof(bind_addr);
    assert(getsockname(fd, (struct sockaddr *)&bind_addr, &blen) == 0);
    upstream_udp_fd = fd;
    upstream_udp_port = ntohs(bind_addr.sin6_port);
    proxy_udp_port = unused_port(SOCK_DGRAM);

    int clients_n = 16;
    pthread_t upstream;
    assert(pthread_create(&upstream, NULL, udp_dns_cache_upstream_run, &clients_n) == 0);
    assert(cwist_proxy_udp_forward(proxy_udp_port, "localhost", upstream_udp_port).error.err_i16 ==
           0);
    cwist_shutdown_reset();
    pthread_t proxy;
    assert(pthread_create(&proxy, NULL, proxy_run, NULL) == 0);
    usleep(50000);

    struct sockaddr_in proxy_addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
        .sin_port = htons(proxy_udp_port),
    };
    struct timeval tv = {.tv_sec = 2};
    for (int i = 0; i < clients_n; i++) {
        uint16_t cp;
        int c = loopback_socket(SOCK_DGRAM, &cp);
        assert(setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0);
        unsigned char msg[4] = {'u', 'd', 'p', (unsigned char)i};
        udp_exchange(c, &proxy_addr, msg, sizeof(msg));
        close(c);
    }
    assert(cwist_proxy_transport_udp_resolve_count() == 1);

    assert(pthread_join(upstream, NULL) == 0);
    cwist_shutdown_request();
    assert(pthread_join(proxy, NULL) == 0);
    assert(proxy_result == 0);
    cwist_proxy_reset();
    cwist_shutdown_reset();
    puts("test_proxy_transport: UDP upstream DNS address caching passed");
}

int main(void) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < 4096) {
        rlim_t target = 8192;
        if (rl.rlim_max != RLIM_INFINITY && target > rl.rlim_max) target = rl.rlim_max;
        rl.rlim_cur = target;
        (void)setrlimit(RLIMIT_NOFILE, &rl);
    }

    test_registration_validation();

    upstream_tcp_fd = loopback_socket(SOCK_STREAM, &upstream_tcp_port);
    assert(listen(upstream_tcp_fd, 4) == 0);
    upstream_udp_fd = loopback_socket(SOCK_DGRAM, &upstream_udp_port);
    proxy_tcp_port = unused_port(SOCK_STREAM);
    proxy_udp_port = unused_port(SOCK_DGRAM);

    pthread_t tcp_upstream;
    pthread_t udp_upstream;
    assert(pthread_create(&tcp_upstream, NULL, tcp_upstream_run, NULL) == 0);
    assert(pthread_create(&udp_upstream, NULL, udp_upstream_run, NULL) == 0);

    assert(cwist_proxy_tcp_forward(proxy_tcp_port, "127.0.0.1", upstream_tcp_port).error.err_i16 ==
           0);
    assert(cwist_proxy_udp_forward(proxy_udp_port, "127.0.0.1", upstream_udp_port).error.err_i16 ==
           0);
    cwist_shutdown_reset();
    pthread_t proxy;
    assert(pthread_create(&proxy, NULL, proxy_run, NULL) == 0);

    tcp_exchange("PING\r\n", "+PONG\r\n");
    tcp_exchange("CONNECT {}\r\n", "INFO {\"server_id\":\"test\"}\r\n");
    tcp_exchange("version\r\n", "VERSION 1.6.0\r\n");
    test_upstream_half_close();
    test_tcp_full_duplex();

    int udp = socket(AF_INET, SOCK_DGRAM, 0);
    assert(udp >= 0);
    struct timeval timeout = {.tv_sec = 2};
    assert(setsockopt(udp, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    struct sockaddr_in proxy_addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
        .sin_port = htons(proxy_udp_port),
    };
    const unsigned char dns_query[] = {0x12, 0x34, 0x01, 0x00, 0x00, 0x01,
                                       0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    unsigned char ntp_query[48] = {0x23};
    usleep(50000);
    udp_exchange(udp, &proxy_addr, dns_query, sizeof(dns_query));
    udp_exchange(udp, &proxy_addr, ntp_query, sizeof(ntp_query));
    /* #1868: valid 0-byte UDP datagrams must be forwarded in both directions. */
    {
        unsigned char dummy = 0;
        assert(sendto(udp, &dummy, 0, MSG_NOSIGNAL, (const struct sockaddr *)&proxy_addr,
                      sizeof(proxy_addr)) == 0);
        assert(recv(udp, &dummy, 1, 0) == 0);
        puts("test_proxy_transport: UDP 0-byte datagram forwarding passed");
    }
    close(udp);

    assert(pthread_join(tcp_upstream, NULL) == 0);
    assert(pthread_join(udp_upstream, NULL) == 0);
    cwist_shutdown_request();
    assert(pthread_join(proxy, NULL) == 0);
    assert(proxy_result == 0);
    cwist_proxy_reset();
    cwist_shutdown_reset();
    test_udp_eviction_overlap();
    test_udp_burst_reactivation();
    test_udp_dns_cache();

    /* #1698: rapid burst of datagrams from > 1024 distinct source ports must
     * flush/close retired sessions promptly instead of exhausting FDs. */
    {
        upstream_udp_fd = loopback_socket(SOCK_DGRAM, &upstream_udp_port);
        proxy_udp_port = unused_port(SOCK_DGRAM);
        assert(cwist_proxy_udp_forward(proxy_udp_port, "127.0.0.1", upstream_udp_port).error.err_i16 == 0);
        cwist_shutdown_reset();
        pthread_t flood_proxy;
        assert(pthread_create(&flood_proxy, NULL, proxy_run, NULL) == 0);
        usleep(50000);

        struct sockaddr_in faddr = {
            .sin_family = AF_INET,
            .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
            .sin_port = htons(proxy_udp_port),
        };
        const int total_senders = 1200;
        unsigned char byte = 0x42;
        for (int i = 0; i < total_senders; i++) {
            uint16_t p;
            int s = loopback_socket(SOCK_DGRAM, &p);
            (void)sendto(s, &byte, 1, MSG_NOSIGNAL, (struct sockaddr *)&faddr, sizeof(faddr));
            close(s);
        }
        /* Wait briefly for listener to process batches and flush retired FDs. */
        usleep(200000);

        /* Drain any flood datagrams already queued on upstream_udp_fd and
         * retry the marker on receive timeout: a 1200-datagram burst can fill
         * the kernel's default UDP receive buffer on either the proxy listener
         * or upstream_udp_fd and silently drop the first marker probe. */
        unsigned char rx;
        while (recv(upstream_udp_fd, &rx, 1, MSG_DONTWAIT) == 1) {
        }
        uint16_t cp;
        int probe = loopback_socket(SOCK_DGRAM, &cp);
        unsigned char marker = 0x7e;
        struct timeval tv = {.tv_sec = 0, .tv_usec = 100000};
        assert(setsockopt(upstream_udp_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0);
        bool saw_marker = false;
        for (int attempt = 0; attempt < 50 && !saw_marker; attempt++) {
            assert(sendto(probe, &marker, 1, MSG_NOSIGNAL, (struct sockaddr *)&faddr,
                          sizeof(faddr)) == 1);
            for (;;) {
                ssize_t n = recv(upstream_udp_fd, &rx, 1, 0);
                if (n == 1) {
                    if (rx == marker) {
                        saw_marker = true;
                        break;
                    }
                    continue;
                }
                if (n < 0 && errno == EINTR) continue;
                break;
            }
        }
        assert(saw_marker);
        close(probe);
        cwist_shutdown_request();
        assert(pthread_join(flood_proxy, NULL) == 0);
        assert(proxy_result == 0);
        close(upstream_udp_fd);
        cwist_proxy_reset();
        cwist_shutdown_reset();
        puts("test_proxy_transport: UDP retired-session flood bounded passed");
    }

    puts("test_proxy_transport: TCP Redis/NATS/Memcached and UDP DNS/NTP passed");
    return 0;
}
