#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L

#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/net/proxy/proxy.h>
#include <cwist/sys/app/shutdown.h>
#include "transport_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define PROXY_TRANSPORT_CONNECT_TIMEOUT_MS 5000
#define PROXY_TRANSPORT_IDLE_TIMEOUT_MS 120000
#define PROXY_TRANSPORT_POLL_MS 100
#define PROXY_TCP_MAX_CONNECTIONS 256
#define PROXY_UDP_MAX_SESSIONS 1024
#define PROXY_UDP_MAX_DGRAM 65535
#define PROXY_UDP_MAX_BATCH 64
#define PROXY_UDP_MAX_RETIRED 64
#define PROXY_UDP_ADDR_TTL_MS 30000
#define PROXY_UDP_ADDR_RETRY_MS 5000

typedef struct proxy_transport_rule {
    int transport;
    unsigned short origin_port;
    char *target_host;
    unsigned short target_port;
    int listen_fd;
    pthread_t thread;
    bool thread_started;
    struct proxy_transport_rule *next;
} proxy_transport_rule;

typedef struct proxy_tcp_conn {
    int client_fd;
    char *target_host;
    unsigned short target_port;
} proxy_tcp_conn;

typedef struct proxy_udp_session {
    int fd;
    struct sockaddr_storage client;
    socklen_t client_len;
    uint64_t last_active_ms;
    struct proxy_udp_session *next;
} proxy_udp_session;

typedef struct proxy_udp_addr_cache {
    struct sockaddr_storage addr;
    socklen_t addr_len;
    int family;
    int socktype;
    int protocol;
    bool valid;
    bool attempted;
    uint64_t expires_ms;
} proxy_udp_addr_cache;

static pthread_mutex_t g_transport_lock = PTHREAD_MUTEX_INITIALIZER;
static proxy_transport_rule *g_transport_rules;
static size_t g_transport_rule_count;
static atomic_int g_transport_running;
static atomic_size_t g_tcp_connection_count;
static atomic_uint_fast64_t g_udp_resolve_count;
static int g_transport_connect_timeout_ms = PROXY_TRANSPORT_CONNECT_TIMEOUT_MS;

static uint64_t proxy_transport_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static bool proxy_transport_active(void) {
    return atomic_load(&g_transport_running) && atomic_load(&g_cwist_running);
}

static void proxy_transport_set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static void proxy_transport_set_cloexec(int fd) {
    int fl = fcntl(fd, F_GETFD, 0);
    if (fl >= 0) (void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
}

static int proxy_transport_socket(int family, int socktype, int protocol) {
    int fd;
#if defined(SOCK_CLOEXEC) && SOCK_CLOEXEC != 0
    fd = socket(family, socktype | SOCK_CLOEXEC, protocol);
    if (fd >= 0) return fd;
    if (errno != EINVAL && errno != EPROTOTYPE) return -1;
#endif
    fd = socket(family, socktype, protocol);
    if (fd >= 0) proxy_transport_set_cloexec(fd);
    return fd;
}

static int proxy_transport_accept(int listen_fd) {
    int fd;
#if defined(__linux__) && defined(SOCK_CLOEXEC) && SOCK_CLOEXEC != 0
    fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
    if (fd >= 0) return fd;
    if (errno != ENOSYS && errno != EINVAL) return -1;
#endif
    fd = accept(listen_fd, NULL, NULL);
    if (fd >= 0) proxy_transport_set_cloexec(fd);
    return fd;
}

static int proxy_transport_listener(int transport, unsigned short port) {
    char service[8];
    snprintf(service, sizeof(service), "%hu", port);
    struct addrinfo hints = {
        .ai_family = AF_UNSPEC,
        .ai_socktype = transport == CWIST_PROXY_TRANSPORT_TCP ? SOCK_STREAM : SOCK_DGRAM,
        .ai_flags = AI_PASSIVE,
    };
    struct addrinfo *addrs = NULL;
    if (getaddrinfo(NULL, service, &hints, &addrs) != 0) return -1;
    int fd = -1;
    for (struct addrinfo *ai = addrs; ai; ai = ai->ai_next) {
        fd = proxy_transport_socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        int one = 1;
        (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (ai->ai_family == AF_INET6) {
            int zero = 0;
            (void)setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(zero));
        }
        proxy_transport_set_nonblock(fd);
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) == 0 &&
            (transport != CWIST_PROXY_TRANSPORT_TCP || listen(fd, 128) == 0)) {
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(addrs);
    return fd;
}

static int proxy_transport_upstream(const char *target_host, unsigned short target_port,
                                    int transport) {
    char service[8];
    snprintf(service, sizeof(service), "%hu", target_port);
    struct addrinfo hints = {
        .ai_family = AF_UNSPEC,
        .ai_socktype = transport == CWIST_PROXY_TRANSPORT_TCP ? SOCK_STREAM : SOCK_DGRAM,
    };
    struct addrinfo *addrs = NULL;
    if (getaddrinfo(target_host, service, &hints, &addrs) != 0) return -1;
    int timeout_ms = g_transport_connect_timeout_ms > 0
                         ? g_transport_connect_timeout_ms
                         : PROXY_TRANSPORT_CONNECT_TIMEOUT_MS;
    uint64_t deadline = proxy_transport_now_ms() + (uint64_t)timeout_ms;
    int fd = -1;
    for (struct addrinfo *ai = addrs; ai; ai = ai->ai_next) {
        if (transport == CWIST_PROXY_TRANSPORT_TCP && proxy_transport_now_ms() >= deadline) break;
        fd = proxy_transport_socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        proxy_transport_set_nonblock(fd);
        if (transport == CWIST_PROXY_TRANSPORT_UDP) {
            if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        } else if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0 || errno == EINPROGRESS) {
            struct pollfd pfd = {.fd = fd, .events = POLLOUT};
            int rc;
            for (;;) {
                uint64_t now = proxy_transport_now_ms();
                if (now >= deadline) {
                    rc = 0;
                    break;
                }
                uint64_t remaining = deadline - now;
                int wait_ms = remaining > (uint64_t)INT_MAX ? INT_MAX : (int)remaining;
                rc = poll(&pfd, 1, wait_ms);
                if (rc < 0 && errno == EINTR) continue;
                break;
            }
            int error = 0;
            socklen_t error_len = sizeof(error);
            if (rc > 0 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &error_len) == 0 &&
                error == 0) {
                break;
            }
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(addrs);
    return fd;
}

typedef struct proxy_tcp_buf {
    unsigned char data[16384];
    size_t off;
    size_t len;
} proxy_tcp_buf;

/* Flush as many bytes as possible from @p b into non-blocking socket @p fd.
 * Returns true if the socket remains writable (either drained or EAGAIN),
 * false on a hard write error. */
static bool proxy_tcp_flush_buf(int fd, proxy_tcp_buf *b, uint64_t *last_active_ms) {
    while (b->len > 0) {
        ssize_t n = send(fd, b->data + b->off, b->len, MSG_NOSIGNAL);
        if (n > 0) {
            b->off += (size_t)n;
            b->len -= (size_t)n;
            if (b->len == 0) b->off = 0;
            *last_active_ms = proxy_transport_now_ms();
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;
        return false;
    }
    return true;
}

/* Read available bytes from non-blocking socket @p fd into @p b.
 * Sets @p *rd_open = false on EOF or hard read error. */
static void proxy_tcp_read_buf(int fd, proxy_tcp_buf *b, bool *rd_open, uint64_t *last_active_ms) {
    if (b->off > 0 && b->len > 0) {
        memmove(b->data, b->data + b->off, b->len);
        b->off = 0;
    } else if (b->len == 0) {
        b->off = 0;
    }
    size_t avail = sizeof(b->data) - b->len;
    if (avail == 0) return;
    for (;;) {
        ssize_t n = recv(fd, b->data + b->len, avail, 0);
        if (n > 0) {
            b->len += (size_t)n;
            *last_active_ms = proxy_transport_now_ms();
            return;
        }
        if (n == 0) {
            *rd_open = false;
            return;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;
        *rd_open = false;
        return;
    }
}

static void *proxy_tcp_relay(void *arg) {
    proxy_tcp_conn *conn = arg;
    int client_fd = conn->client_fd;
    char *target_host = conn->target_host;
    unsigned short target_port = conn->target_port;
    cwist_free(conn);
    int upstream_fd = proxy_transport_upstream(target_host, target_port, CWIST_PROXY_TRANSPORT_TCP);
    cwist_free(target_host);
    if (upstream_fd < 0) {
        close(client_fd);
        atomic_fetch_sub(&g_tcp_connection_count, 1);
        return NULL;
    }
    proxy_transport_set_nonblock(client_fd);
    bool client_rd_open = true;
    bool upstream_rd_open = true;
    bool client_wr_closed = false;
    bool upstream_wr_closed = false;
    proxy_tcp_buf c2u = {.off = 0, .len = 0};
    proxy_tcp_buf u2c = {.off = 0, .len = 0};
    uint64_t last_active_ms = proxy_transport_now_ms();

    while (proxy_transport_active()) {
        if (!client_rd_open && c2u.len == 0 && !upstream_wr_closed) {
            (void)shutdown(upstream_fd, SHUT_WR);
            upstream_wr_closed = true;
        }
        if (!upstream_rd_open && u2c.len == 0 && !client_wr_closed) {
            (void)shutdown(client_fd, SHUT_WR);
            client_wr_closed = true;
        }
        if (client_wr_closed && upstream_wr_closed) break;

        uint64_t now = proxy_transport_now_ms();
        if (now - last_active_ms >= PROXY_TRANSPORT_IDLE_TIMEOUT_MS) break;

        struct pollfd fds[2] = {
            {.fd = client_fd, .events = 0},
            {.fd = upstream_fd, .events = 0},
        };
        if (client_rd_open && !upstream_wr_closed && c2u.len < sizeof(c2u.data)) {
            fds[0].events |= POLLIN;
        }
        if (!client_wr_closed && u2c.len > 0) {
            fds[0].events |= POLLOUT;
        }
        if (fds[0].events == 0) fds[0].fd = -1;

        if (upstream_rd_open && !client_wr_closed && u2c.len < sizeof(u2c.data)) {
            fds[1].events |= POLLIN;
        }
        if (!upstream_wr_closed && c2u.len > 0) {
            fds[1].events |= POLLOUT;
        }
        if (fds[1].events == 0) fds[1].fd = -1;
        if (fds[0].fd < 0 && fds[1].fd < 0) break;

        int rc = poll(fds, 2, PROXY_TRANSPORT_POLL_MS);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (rc == 0) continue;

        /* Flush pending writes first so buffer space frees up for reads. */
        if (!client_wr_closed && u2c.len > 0 && (fds[0].revents & (POLLOUT | POLLERR | POLLHUP))) {
            if (!proxy_tcp_flush_buf(client_fd, &u2c, &last_active_ms)) {
                u2c.off = 0;
                u2c.len = 0;
                client_wr_closed = true;
                upstream_rd_open = false;
                (void)shutdown(upstream_fd, SHUT_RD);
            }
        }
        if (!upstream_wr_closed && c2u.len > 0 &&
            (fds[1].revents & (POLLOUT | POLLERR | POLLHUP))) {
            if (!proxy_tcp_flush_buf(upstream_fd, &c2u, &last_active_ms)) {
                c2u.off = 0;
                c2u.len = 0;
                upstream_wr_closed = true;
                client_rd_open = false;
                (void)shutdown(client_fd, SHUT_RD);
            }
        }

        if (client_rd_open && !upstream_wr_closed && c2u.len < sizeof(c2u.data) &&
            (fds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            proxy_tcp_read_buf(client_fd, &c2u, &client_rd_open, &last_active_ms);
            if (c2u.len > 0 && !proxy_tcp_flush_buf(upstream_fd, &c2u, &last_active_ms)) {
                c2u.off = 0;
                c2u.len = 0;
                upstream_wr_closed = true;
                client_rd_open = false;
                (void)shutdown(client_fd, SHUT_RD);
            }
        }
        if (upstream_rd_open && !client_wr_closed && u2c.len < sizeof(u2c.data) &&
            (fds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            proxy_tcp_read_buf(upstream_fd, &u2c, &upstream_rd_open, &last_active_ms);
            if (u2c.len > 0 && !proxy_tcp_flush_buf(client_fd, &u2c, &last_active_ms)) {
                u2c.off = 0;
                u2c.len = 0;
                client_wr_closed = true;
                upstream_rd_open = false;
                (void)shutdown(upstream_fd, SHUT_RD);
            }
        }
    }
    close(client_fd);
    close(upstream_fd);
    atomic_fetch_sub(&g_tcp_connection_count, 1);
    return NULL;
}

static void *proxy_tcp_listener(void *arg) {
    proxy_transport_rule *rule = arg;
    while (proxy_transport_active()) {
        struct pollfd pfd = {.fd = rule->listen_fd, .events = POLLIN};
        int rc = poll(&pfd, 1, PROXY_TRANSPORT_POLL_MS);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (rc == 0) continue;
        int client_fd = proxy_transport_accept(rule->listen_fd);
        if (client_fd < 0) {
            int err = errno;
            if (err == EBADF || err == EINVAL || err == ENOTSOCK || err == EFAULT) {
                break;
            }
            if (err == EMFILE || err == ENFILE || err == ENOBUFS || err == ENOMEM) {
                struct timespec backoff = {.tv_sec = 0, .tv_nsec = 20000000L};
                (void)nanosleep(&backoff, NULL);
            }
            continue;
        }
        size_t active = atomic_fetch_add(&g_tcp_connection_count, 1) + 1;
        if (active > PROXY_TCP_MAX_CONNECTIONS) {
            atomic_fetch_sub(&g_tcp_connection_count, 1);
            close(client_fd);
            continue;
        }
        proxy_tcp_conn *conn = cwist_alloc(sizeof(*conn));
        if (!conn) {
            atomic_fetch_sub(&g_tcp_connection_count, 1);
            close(client_fd);
            continue;
        }
        conn->client_fd = client_fd;
        conn->target_host = cwist_strdup(rule->target_host);
        conn->target_port = rule->target_port;
        if (!conn->target_host) {
            atomic_fetch_sub(&g_tcp_connection_count, 1);
            close(client_fd);
            cwist_free(conn);
            continue;
        }
        cwist_gc_scope_disown(conn);
        cwist_gc_scope_disown(conn->target_host);
        pthread_t thread;
        if (pthread_create(&thread, NULL, proxy_tcp_relay, conn) != 0) {
            atomic_fetch_sub(&g_tcp_connection_count, 1);
            close(client_fd);
            cwist_free(conn->target_host);
            cwist_free(conn);
            continue;
        }
        pthread_detach(thread);
    }
    return NULL;
}

static bool proxy_udp_same_client(const proxy_udp_session *session,
                                  const struct sockaddr_storage *addr, socklen_t addr_len) {
    if (!session || !addr) return false;
    if (session->client_len < (socklen_t)sizeof(sa_family_t) ||
        addr_len < (socklen_t)sizeof(sa_family_t)) {
        return false;
    }
    if (session->client.ss_family != addr->ss_family) return false;
    if (addr->ss_family == AF_INET) {
        if (session->client_len < (socklen_t)sizeof(struct sockaddr_in) ||
            addr_len < (socklen_t)sizeof(struct sockaddr_in)) {
            return false;
        }
        const struct sockaddr_in *a = (const struct sockaddr_in *)&session->client;
        const struct sockaddr_in *b = (const struct sockaddr_in *)addr;
        return a->sin_port == b->sin_port && a->sin_addr.s_addr == b->sin_addr.s_addr;
    }
    if (addr->ss_family == AF_INET6) {
        if (session->client_len < (socklen_t)sizeof(struct sockaddr_in6) ||
            addr_len < (socklen_t)sizeof(struct sockaddr_in6)) {
            return false;
        }
        const struct sockaddr_in6 *a = (const struct sockaddr_in6 *)&session->client;
        const struct sockaddr_in6 *b = (const struct sockaddr_in6 *)addr;
        return a->sin6_port == b->sin6_port &&
               memcmp(&a->sin6_addr, &b->sin6_addr, sizeof(a->sin6_addr)) == 0 &&
               a->sin6_scope_id == b->sin6_scope_id;
    }
    return session->client_len == addr_len && memcmp(&session->client, addr, addr_len) == 0;
}

static int proxy_udp_open_upstream(const proxy_transport_rule *rule, proxy_udp_addr_cache *cache,
                                   uint64_t now) {
    if (cache->valid && now < cache->expires_ms) {
        int fd = socket(cache->family, cache->socktype, cache->protocol);
        if (fd >= 0) {
            proxy_transport_set_nonblock(fd);
            if (connect(fd, (const struct sockaddr *)&cache->addr, cache->addr_len) == 0) {
                return fd;
            }
            close(fd);
        }
        cache->valid = false;
    } else if (!cache->valid && cache->attempted && now < cache->expires_ms) {
        return -1;
    }

    char service[8];
    snprintf(service, sizeof(service), "%hu", rule->target_port);
    struct addrinfo hints = {
        .ai_family = AF_UNSPEC,
        .ai_socktype = SOCK_DGRAM,
    };
    struct addrinfo *addrs = NULL;
    atomic_fetch_add_explicit(&g_udp_resolve_count, 1, memory_order_relaxed);
    if (getaddrinfo(rule->target_host, service, &hints, &addrs) != 0) {
        cache->valid = false;
        cache->attempted = true;
        cache->expires_ms = proxy_transport_now_ms() + PROXY_UDP_ADDR_RETRY_MS;
        return -1;
    }

    int fd = -1;
    for (struct addrinfo *ai = addrs; ai; ai = ai->ai_next) {
        if (ai->ai_addrlen > sizeof(cache->addr)) continue;
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        proxy_transport_set_nonblock(fd);
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
            memset(&cache->addr, 0, sizeof(cache->addr));
            memcpy(&cache->addr, ai->ai_addr, ai->ai_addrlen);
            cache->addr_len = ai->ai_addrlen;
            cache->family = ai->ai_family;
            cache->socktype = ai->ai_socktype;
            cache->protocol = ai->ai_protocol;
            cache->valid = true;
            cache->attempted = true;
            cache->expires_ms = proxy_transport_now_ms() + PROXY_UDP_ADDR_TTL_MS;
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(addrs);
    if (fd < 0) {
        cache->valid = false;
        cache->attempted = true;
        cache->expires_ms = proxy_transport_now_ms() + PROXY_UDP_ADDR_RETRY_MS;
    }
    return fd;
}

static proxy_udp_session *proxy_udp_session_new(proxy_transport_rule *rule,
                                                proxy_udp_addr_cache *addr_cache,
                                                const struct sockaddr_storage *client,
                                                socklen_t client_len, uint64_t now) {
    int fd = proxy_udp_open_upstream(rule, addr_cache, now);
    if (fd < 0) return NULL;
    proxy_udp_session *session = cwist_alloc(sizeof(*session));
    if (!session) {
        close(fd);
        return NULL;
    }
    session->fd = fd;
    memset(&session->client, 0, sizeof(session->client));
    memcpy(&session->client, client, client_len);
    session->client_len = client_len;
    session->last_active_ms = now;
    session->next = NULL;
    return session;
}

/* Forward the datagrams already queued on an evicted session's upstream
 * socket before it is closed. Its response can arrive while the listener is
 * still reading the burst of new clients that evicted it, after the poll that
 * would have reported it; closing the socket would drop that response. */
static void proxy_udp_flush_retired(const proxy_transport_rule *rule, proxy_udp_session *session,
                                    unsigned char *buf, size_t cap) {
    for (; session; session = session->next) {
        for (size_t drained = 0; drained < PROXY_UDP_MAX_BATCH; drained++) {
            ssize_t n = recv(session->fd, buf, cap, MSG_DONTWAIT);
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }
            (void)sendto(rule->listen_fd, buf, (size_t)n, MSG_NOSIGNAL,
                         (struct sockaddr *)&session->client, session->client_len);
        }
    }
}

static void proxy_udp_close_sessions(proxy_udp_session *session) {
    while (session) {
        proxy_udp_session *next = session->next;
        close(session->fd);
        cwist_free(session);
        session = next;
    }
}

static void *proxy_udp_listener(void *arg) {
    proxy_transport_rule *rule = arg;
    proxy_udp_addr_cache addr_cache;
    memset(&addr_cache, 0, sizeof(addr_cache));
    proxy_udp_session *sessions = NULL;
    proxy_udp_session *retired = NULL;
    size_t session_count = 0;
    size_t retired_count = 0;
    unsigned char buf[PROXY_UDP_MAX_DGRAM];
    while (proxy_transport_active()) {
        struct pollfd fds[PROXY_UDP_MAX_SESSIONS + 1];
        proxy_udp_session *owners[PROXY_UDP_MAX_SESSIONS];
        size_t count = 0;
        fds[0] = (struct pollfd){.fd = rule->listen_fd, .events = POLLIN};
        for (proxy_udp_session *s = sessions; s && count < PROXY_UDP_MAX_SESSIONS; s = s->next) {
            owners[count] = s;
            fds[count + 1] = (struct pollfd){.fd = s->fd, .events = POLLIN};
            count++;
        }
        int rc = poll(fds, count + 1, PROXY_TRANSPORT_POLL_MS);
        if (rc < 0 && errno != EINTR) break;
        uint64_t now = proxy_transport_now_ms();
        if (rc > 0) {
            for (size_t i = 0; i < count; i++) {
                if (!(fds[i + 1].revents & (POLLIN | POLLERR))) continue;
                proxy_udp_session *session = owners[i];
                ssize_t n;
                do {
                    n = recv(session->fd, buf, sizeof(buf), 0);
                } while (n < 0 && errno == EINTR);
                if (n >= 0) {
                    session->last_active_ms = now;
                    (void)sendto(rule->listen_fd, buf, (size_t)n, MSG_NOSIGNAL,
                                 (struct sockaddr *)&session->client, session->client_len);
                }
            }
        }
        if (rc > 0 && (fds[0].revents & (POLLIN | POLLERR))) {
            for (size_t batch = 0; batch < PROXY_UDP_MAX_BATCH; batch++) {
                struct sockaddr_storage client;
                socklen_t client_len = sizeof(client);
                ssize_t n = recvfrom(rule->listen_fd, buf, sizeof(buf), 0,
                                     (struct sockaddr *)&client, &client_len);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                proxy_udp_session *session = sessions;
                proxy_udp_session *previous = NULL;
                while (session && !proxy_udp_same_client(session, &client, client_len)) {
                    previous = session;
                    session = session->next;
                }
                if (session) {
                    if (previous) {
                        previous->next = session->next;
                        session->next = sessions;
                        sessions = session;
                    }
                } else {
                    session = NULL;
                    proxy_udp_session **retired_link = &retired;
                    while (*retired_link) {
                        if (proxy_udp_same_client(*retired_link, &client, client_len)) {
                            session = *retired_link;
                            *retired_link = session->next;
                            retired_count--;
                            if (session_count >= PROXY_UDP_MAX_SESSIONS && sessions) {
                                proxy_udp_session **oldest = &sessions;
                                while ((*oldest)->next) oldest = &(*oldest)->next;
                                proxy_udp_session *victim = *oldest;
                                *oldest = NULL;
                                victim->next = retired;
                                retired = victim;
                                retired_count++;
                                session_count--;
                            }
                            session->next = sessions;
                            sessions = session;
                            session_count++;
                            break;
                        }
                        retired_link = &(*retired_link)->next;
                    }
                    if (!session) {
                        session = proxy_udp_session_new(rule, &addr_cache, &client, client_len,
                                                        now);
                        if (session) {
                            if (session_count >= PROXY_UDP_MAX_SESSIONS && sessions) {
                                proxy_udp_session **oldest = &sessions;
                                while ((*oldest)->next) oldest = &(*oldest)->next;
                                proxy_udp_session *victim = *oldest;
                                *oldest = NULL;
                                victim->next = retired;
                                retired = victim;
                                retired_count++;
                                session_count--;
                            }
                            session->next = sessions;
                            sessions = session;
                            session_count++;
                        }
                    }
                }
                if (session) {
                    session->last_active_ms = now;
                    (void)send(session->fd, buf, (size_t)n, MSG_NOSIGNAL);
                }
                if (retired_count >= PROXY_UDP_MAX_RETIRED) {
                    proxy_udp_flush_retired(rule, retired, buf, sizeof(buf));
                    proxy_udp_close_sessions(retired);
                    retired = NULL;
                    retired_count = 0;
                }
            }
        }
        if (retired) {
            proxy_udp_flush_retired(rule, retired, buf, sizeof(buf));
            proxy_udp_close_sessions(retired);
            retired = NULL;
            retired_count = 0;
        }
        proxy_udp_session **link = &sessions;
        while (*link) {
            proxy_udp_session *session = *link;
            if (now - session->last_active_ms <= PROXY_TRANSPORT_IDLE_TIMEOUT_MS) {
                link = &session->next;
                continue;
            }
            *link = session->next;
            close(session->fd);
            cwist_free(session);
            session_count--;
        }
    }
    proxy_udp_close_sessions(sessions);
    proxy_udp_close_sessions(retired);
    return NULL;
}

cwist_error_t cwist_proxy_transport_add(int transport, unsigned short origin_port,
                                        const char *target_host, unsigned short target_port) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    if ((transport != CWIST_PROXY_TRANSPORT_TCP && transport != CWIST_PROXY_TRANSPORT_UDP) ||
        origin_port == 0 || target_port == 0 || !target_host || !target_host[0]) {
        return err;
    }
    proxy_transport_rule *rule = cwist_alloc(sizeof(*rule));
    if (!rule) return err;
    memset(rule, 0, sizeof(*rule));
    rule->listen_fd = -1;
    rule->target_host = cwist_alloc(strlen(target_host) + 1);
    if (!rule->target_host) {
        cwist_free(rule);
        return err;
    }
    strcpy(rule->target_host, target_host);
    rule->transport = transport;
    rule->origin_port = origin_port;
    rule->target_port = target_port;

    pthread_mutex_lock(&g_transport_lock);
    if (atomic_load(&g_transport_running)) {
        pthread_mutex_unlock(&g_transport_lock);
        cwist_free(rule->target_host);
        cwist_free(rule);
        return err;
    }
    for (proxy_transport_rule *existing = g_transport_rules; existing; existing = existing->next) {
        if (existing->transport == transport && existing->origin_port == origin_port) {
            pthread_mutex_unlock(&g_transport_lock);
            cwist_free(rule->target_host);
            cwist_free(rule);
            return err;
        }
    }
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(rule);
        cwist_gc_scope_disown(rule->target_host);
    }
    rule->next = g_transport_rules;
    g_transport_rules = rule;
    g_transport_rule_count++;
    pthread_mutex_unlock(&g_transport_lock);
    err.error.err_i16 = 0;
    return err;
}

size_t cwist_proxy_transport_count(void) {
    pthread_mutex_lock(&g_transport_lock);
    size_t count = g_transport_rule_count;
    pthread_mutex_unlock(&g_transport_lock);
    return count;
}

int cwist_proxy_transport_start(void) {
    pthread_mutex_lock(&g_transport_lock);
    if (g_transport_rule_count == 0 || atomic_load(&g_transport_running)) {
        pthread_mutex_unlock(&g_transport_lock);
        return g_transport_rule_count == 0 ? 0 : -1;
    }
    g_transport_connect_timeout_ms = cwist_proxy.connect_timeout_ms > 0
                                         ? cwist_proxy.connect_timeout_ms
                                         : PROXY_TRANSPORT_CONNECT_TIMEOUT_MS;
    atomic_store(&g_transport_running, 1);
    proxy_transport_rule *failed = NULL;
    for (proxy_transport_rule *rule = g_transport_rules; rule; rule = rule->next) {
        rule->listen_fd = proxy_transport_listener(rule->transport, rule->origin_port);
        if (rule->listen_fd < 0) {
            failed = rule;
            break;
        }
        void *(*entry)(void *) =
            rule->transport == CWIST_PROXY_TRANSPORT_TCP ? proxy_tcp_listener : proxy_udp_listener;
        if (pthread_create(&rule->thread, NULL, entry, rule) != 0) {
            failed = rule;
            break;
        }
        rule->thread_started = true;
    }
    pthread_mutex_unlock(&g_transport_lock);
    if (!failed) return 0;
    cwist_proxy_transport_stop();
    return -1;
}

void cwist_proxy_transport_stop(void) {
    pthread_mutex_lock(&g_transport_lock);
    if (!atomic_load(&g_transport_running)) {
        pthread_mutex_unlock(&g_transport_lock);
        return;
    }
    atomic_store(&g_transport_running, 0);
    proxy_transport_rule *rules = g_transport_rules;
    for (proxy_transport_rule *rule = rules; rule; rule = rule->next) {
        if (rule->listen_fd >= 0) (void)shutdown(rule->listen_fd, SHUT_RDWR);
    }
    pthread_mutex_unlock(&g_transport_lock);
    for (proxy_transport_rule *rule = rules; rule; rule = rule->next) {
        if (rule->thread_started) {
            pthread_join(rule->thread, NULL);
            rule->thread_started = false;
        }
    }
    pthread_mutex_lock(&g_transport_lock);
    for (proxy_transport_rule *rule = rules; rule; rule = rule->next) {
        if (rule->listen_fd >= 0) {
            close(rule->listen_fd);
            rule->listen_fd = -1;
        }
    }
    pthread_mutex_unlock(&g_transport_lock);
}

void cwist_proxy_transport_reset(void) {
    cwist_proxy_transport_stop();
    pthread_mutex_lock(&g_transport_lock);
    proxy_transport_rule *rule = g_transport_rules;
    g_transport_rules = NULL;
    g_transport_rule_count = 0;
    atomic_store_explicit(&g_udp_resolve_count, 0, memory_order_relaxed);
    pthread_mutex_unlock(&g_transport_lock);
    while (rule) {
        proxy_transport_rule *next = rule->next;
        cwist_free(rule->target_host);
        cwist_free(rule);
        rule = next;
    }
}

uint64_t cwist_proxy_transport_udp_resolve_count(void) {
    return (uint64_t)atomic_load_explicit(&g_udp_resolve_count, memory_order_relaxed);
}
