/**
 * @file cwist_redis.c
 * @brief Minimal RESP2 Redis client with connection pooling.
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/net/redis/cwist_redis.h>
#include "redis_frame_internal.h"
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/sys/err/cwist_err.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>
#include <limits.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <pthread.h>
#include <openssl/crypto.h>

#define CWIST_REDIS_BUF_SIZE 65536
#define CWIST_REDIS_LINE_MAX 8192
#define CWIST_REDIS_CONNECT_TIMEOUT_MS 5000
#define CWIST_REDIS_IO_TIMEOUT_MS 30000
/* Maximum accepted bulk-string byte count (512 MiB). Redis's own protocol
 * limit is 512 MiB; cap here so a rogue server can't force a huge alloc. */
#define CWIST_REDIS_MAX_BULK_BYTES ((long long)(512 * 1024 * 1024))
/* Reply-tree guards: XREADGROUP-style replies nest ~4 levels; anything far
 * beyond that (or an absurd element count) means a rogue server. */
#define CWIST_REDIS_MAX_REPLY_DEPTH 16
#define CWIST_REDIS_MAX_REPLY_ELEMENTS (1 << 20)
#define CWIST_REDIS_MAX_REPLY_NODES ((size_t)(1 << 20))
#define CWIST_REDIS_MAX_REPLY_PAYLOAD ((size_t)512 * 1024 * 1024)

/* Limits for the deadline-bounded pooled command. Tighter than the legacy
 * parser: a timed caller (e.g. a per-request rate limiter) never needs huge
 * replies, and every byte must arrive inside the caller's budget anyway. */
#define CWIST_REDIS_TIMED_MAX_ARGC ((size_t)1 << 20)
#define CWIST_REDIS_TIMED_MAX_FRAME ((size_t)512 * 1024 * 1024)
#define CWIST_REDIS_TIMED_MAX_DEPTH 8
#define CWIST_REDIS_TIMED_MAX_NODES ((size_t)65536)
#define CWIST_REDIS_TIMED_MAX_BULK ((size_t)8 * 1024 * 1024)
#define CWIST_REDIS_TIMED_MAX_PAYLOAD ((size_t)16 * 1024 * 1024)

/* Timed sends never raise SIGPIPE (Apple sockets also get SO_NOSIGPIPE). */
#ifdef MSG_NOSIGNAL
#define CWIST_REDIS_NOSIGNAL MSG_NOSIGNAL
#else
#define CWIST_REDIS_NOSIGNAL 0
#endif

struct cwist_redis {
    _Atomic int fd;
    char *host;
    int port;
    char recv_buf[CWIST_REDIS_BUF_SIZE];
    size_t recv_len;
    atomic_int closing;
    pthread_mutex_t mtx;
    /* Leaf lock strictly inner to both pool->mtx and r->mtx, serializing
     * cross-thread shutdown(fd) against close(fd) so a closed fd cannot be
     * reused and shut down on an unrelated socket. */
    pthread_mutex_t fd_mtx;
    /* cwist_redis_subscribe() state, written by the subscribing thread only:
     * set while its message loop runs, and whether its own callback closed
     * the handle (the loop then frees it on exit). */
    atomic_int sub_active;
    pthread_t sub_thread;
    bool sub_close_deferred;
    /* True for handles owned by a cwist_redis_pool_t (never closed
     * concurrently via cwist_redis_close()). */
    bool pooled;
    /* True when a direct handle hit a transport/parse error or left unread
     * bytes, so subsequent commands fail cleanly without closing r->fd out
     * from under a concurrent cwist_redis_close() shutdown(). */
    bool poisoned;
    /* Generation of pool auth/db config last applied to this connection. */
    uint64_t applied_gen;
};

struct cwist_redis_pool {
    char *host;
    int port;
    size_t max_conns;
    cwist_redis_t **conns;
    bool *available;
    pthread_mutex_t mtx;
    pthread_cond_t cond;
    /* Process that created the pool; timed commands from any other process
     * (a fork() child) are rejected because the sockets are shared. */
    pid_t owner_pid;
    /* Peer address resolved at creation, reused for reconnects so request
     * paths never perform DNS. peer_len == 0 means unknown (no reconnect). */
    struct sockaddr_storage peer;
    socklen_t peer_len;
    /* Wake pipe for timed acquirers: they poll() the read end because
     * condition-variable and nanosleep timeouts can be coalesced by tens of
     * milliseconds (observed ~70-150 ms on background-QoS macOS) while poll()
     * timeouts stay precise. Releases write one byte while timed_waiters > 0.
     * -1 when unavailable; timed waits then fall back to the condition. */
    int wake_rd;
    int wake_wr;
    size_t timed_waiters;
    size_t waiters;
    bool destroying;
    /* Optional AUTH password and SELECT database index replayed on connect/reconnect. */
    char *auth_password;
    size_t auth_password_len;
    int db_index;
    bool has_db_index;
    uint64_t config_gen;
};

/** Build a failed CWIST_ERR_INT16 result carrying @p code (a negative errno).
 * A bare make_error(CWIST_ERR_INT16) has err_i16 == 0, which reads as success
 * (#982). */
static cwist_error_t redis_fail(int16_t code) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = code;
    return err;
}

/* --- Socket helpers ----------------------------------------------------- */

/** Apply the blocking-API socket timeouts (CWIST_REDIS_IO_TIMEOUT_MS) so
 * legacy calls on a stalled server fail instead of waiting forever. Used for
 * every socket, including ones reopened by redis_reconnect() (#968).
 * @return 0 on success, -1 when a setsockopt() fails. */
static int redis_set_io_timeouts(int fd) {
    struct timeval timeout = {
        .tv_sec = CWIST_REDIS_IO_TIMEOUT_MS / 1000,
        .tv_usec = (CWIST_REDIS_IO_TIMEOUT_MS % 1000) * 1000,
    };
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0)
        return -1;
    return 0;
}

/** Connect a new blocking socket to one resolved address within
 * CWIST_REDIS_CONNECT_TIMEOUT_MS.
 * @return Connected socket fd with I/O timeouts set, or -1. */
static int redis_connect_addr(const struct addrinfo *ai) {
    int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd < 0) return -1;
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        close(fd);
        return -1;
    }
    int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
    if (rc != 0 && (errno == EINPROGRESS || errno == EINTR)) {
        struct pollfd pfd = {.fd = fd, .events = POLLOUT};
        do {
            rc = poll(&pfd, 1, CWIST_REDIS_CONNECT_TIMEOUT_MS);
        } while (rc < 0 && errno == EINTR);
        int error = 0;
        socklen_t error_len = sizeof(error);
        if (rc > 0 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &error_len) == 0 && error == 0)
            rc = 0;
        else
            rc = -1;
    }
    if (rc != 0 || fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) != 0 || redis_set_io_timeouts(fd) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/** Open a blocking TCP connection to the Redis server.
 * Resolves IPv4 and IPv6 (AF_UNSPEC) and tries each address in the order
 * getaddrinfo() returns them, so IPv6 literals, AAAA-only names and hosts
 * with a down first address all work (#967).
 * @param host Server host name, IPv4 or IPv6 address.
 * @param port Server port.
 * @return Connected socket fd on success, -1 on resolution/connection failure. */
static int redis_open_socket(const char *host, int port) {
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) return -1;

    int fd = -1;
    for (const struct addrinfo *ai = res; ai && fd < 0; ai = ai->ai_next)
        fd = redis_connect_addr(ai);
    freeaddrinfo(res);
    return fd;
}

/** Send a complete frame on a blocking socket without defeating SO_SNDTIMEO. */
static int redis_send_all(int fd, const char *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, CWIST_REDIS_NOSIGNAL);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return -ETIMEDOUT;
        return -EIO;
    }
    return 0;
}

/** Read one CRLF-terminated RESP line from the connection's buffered stream,
 * stripping the trailing "\r\n".
 * @param line Output buffer of @p line_len bytes.
 * @param[out] out_len Optional exact length of the returned line without CRLF.
 * @return 0 on success, -1 on I/O error, disconnect, embedded NUL, or line
 *         longer than @p line_len - 1 bytes. Not thread-safe by itself;
 *         callers must hold the connection mutex. */
static int redis_recv_line(cwist_redis_t *r, char *line, size_t line_len, size_t *out_len) {
    size_t i = 0;
    if (out_len) *out_len = 0;
    if (!line || line_len == 0) return -1;
    while (1) {
        if (r->recv_len > 0) {
            size_t pos = 0;
            while (pos < r->recv_len && i < line_len - 1) {
                char c = r->recv_buf[pos++];
                if (c == '\0') {
                    if (pos < r->recv_len) memmove(r->recv_buf, r->recv_buf + pos, r->recv_len - pos);
                    r->recv_len -= pos;
                    return -1;
                }
                if (c == '\n') {
                    if (i == 0 || line[i - 1] != '\r') {
                        if (pos < r->recv_len) memmove(r->recv_buf, r->recv_buf + pos, r->recv_len - pos);
                        r->recv_len -= pos;
                        return -1;
                    }
                    line[--i] = '\0';
                    if (out_len) *out_len = i;
                    if (pos < r->recv_len) memmove(r->recv_buf, r->recv_buf + pos, r->recv_len - pos);
                    r->recv_len -= pos;
                    return 0;
                }
                if (i > 0 && line[i - 1] == '\r') {
                    if (pos < r->recv_len) memmove(r->recv_buf, r->recv_buf + pos, r->recv_len - pos);
                    r->recv_len -= pos;
                    return -1;
                }
                line[i++] = c;
            }
            if (pos < r->recv_len) memmove(r->recv_buf, r->recv_buf + pos, r->recv_len - pos);
            r->recv_len -= pos;
            if (i >= line_len - 1) return -1;
        }
        errno = 0;
        ssize_t n =
            recv(r->fd, r->recv_buf + r->recv_len, CWIST_REDIS_BUF_SIZE - r->recv_len - 1, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        r->recv_len += (size_t)n;
    }
}

/** Read exactly @p len raw bytes from the connection's buffered stream.
 * @return 0 on success, -1 on I/O error or disconnect before @p len bytes
 *         were read. Not thread-safe by itself; callers must hold the
 *         connection mutex. */
static int redis_recv_bytes(cwist_redis_t *r, char *out, size_t len) {
    size_t got = 0;
    while (got < len) {
        if (r->recv_len > 0) {
            size_t take = r->recv_len < (len - got) ? r->recv_len : (len - got);
            memcpy(out + got, r->recv_buf, take);
            memmove(r->recv_buf, r->recv_buf + take, r->recv_len - take);
            r->recv_len -= take;
            got += take;
            continue;
        }
        errno = 0;
        ssize_t n =
            recv(r->fd, r->recv_buf + r->recv_len, CWIST_REDIS_BUF_SIZE - r->recv_len - 1, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        r->recv_len += (size_t)n;
    }
    return 0;
}

/* --- Deadline-bounded socket helpers ------------------------------------ */

/** Current CLOCK_MONOTONIC time in nanoseconds. */
static uint64_t redis_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/** Milliseconds left before @p deadline, rounded up and clamped to INT_MAX;
 * 0 once the deadline has passed. */
static int redis_remaining_ms(uint64_t deadline) {
    if (deadline == UINT64_MAX) return INT_MAX;
    uint64_t now = redis_now_ns();
    if (now >= deadline) return 0;
    uint64_t ms = (deadline - now + 999999u) / 1000000u;
    return ms > (uint64_t)INT_MAX ? INT_MAX : (int)ms;
}

/** Build a CWIST_ERR_INT16 error carrying a (negative errno) code. */
static cwist_error_t redis_code_error(int code) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = (int16_t)code;
    return err;
}

/** Wait until @p fd reports @p events (or an error/hang-up, which the next
 * I/O call surfaces) without passing @p deadline.
 * @return 0 when ready, -ETIMEDOUT, or -EIO when poll() itself fails. */
static int redis_wait_fd(int fd, short events, uint64_t deadline) {
    for (;;) {
        int ms = redis_remaining_ms(deadline);
        if (ms <= 0) return -ETIMEDOUT;
        struct pollfd p = {.fd = fd, .events = events, .revents = 0};
        int n = poll(&p, 1, ms);
        if (n > 0) return 0;
        if (n < 0 && errno != EINTR) return -EIO;
    }
}

/** Write a whole frame before @p deadline without SIGPIPE. @p fd must be in
 * O_NONBLOCK mode: MSG_DONTWAIT is not honoured by send() on every platform
 * (XNU ignores it and blocks on a full send buffer).
 * @return 0, -ETIMEDOUT, or -EIO. A non-zero result may leave a partial
 *         frame on the wire, so the caller must discard the connection. */
static int redis_send_deadline(int fd, const char *buf, size_t len, uint64_t deadline) {
    size_t sent = 0;
    while (sent < len) {
        if (redis_now_ns() >= deadline) return -ETIMEDOUT;
        ssize_t n = send(fd, buf + sent, len - sent, CWIST_REDIS_NOSIGNAL);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS)) {
            int rc = redis_wait_fd(fd, POLLOUT, deadline);
            if (rc != 0) return rc;
            continue;
        }
        return -EIO;
    }
    return 0;
}

/** Append at least one byte to the receive buffer before @p deadline.
 * r->fd must be in O_NONBLOCK mode.
 * @return 0, -ETIMEDOUT, -EIO (error or peer EOF), or -EPROTO (buffer full). */
static int redis_fill_deadline(cwist_redis_t *r, uint64_t deadline) {
    if (r->recv_len >= CWIST_REDIS_BUF_SIZE) return -EPROTO;
    for (;;) {
        if (redis_now_ns() >= deadline) return -ETIMEDOUT;
        ssize_t n = recv(r->fd, r->recv_buf + r->recv_len, CWIST_REDIS_BUF_SIZE - r->recv_len, 0);
        if (n > 0) {
            r->recv_len += (size_t)n;
            return 0;
        }
        if (n == 0) return -EIO;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            int rc = redis_wait_fd(r->fd, POLLIN, deadline);
            if (rc != 0) return rc;
            continue;
        }
        return -EIO;
    }
}

/** Drop @p n consumed bytes from the front of the receive buffer. */
static void redis_consume(cwist_redis_t *r, size_t n) {
    memmove(r->recv_buf, r->recv_buf + n, r->recv_len - n);
    r->recv_len -= n;
}

/** Ensure one complete CRLF line sits at the front of the receive buffer.
 * On success *@p out_len is the line length without CRLF; the caller reads
 * r->recv_buf[0..len) and then consumes len + 2 bytes. Lines longer than
 * CWIST_REDIS_LINE_MAX - 1 bytes, bare LF terminators, and stray CR bytes
 * are protocol errors. */
static int redis_peek_line(cwist_redis_t *r, uint64_t deadline, size_t *out_len) {
    size_t scanned = 0;
    for (;;) {
        char *nl = memchr(r->recv_buf + scanned, '\n', r->recv_len - scanned);
        if (nl) {
            size_t end = (size_t)(nl - r->recv_buf);
            if (end == 0 || r->recv_buf[end - 1] != '\r') return -EPROTO;
            size_t len = end - 1;
            if (len >= CWIST_REDIS_LINE_MAX) return -EPROTO;
            if (memchr(r->recv_buf, '\r', len)) return -EPROTO;
            *out_len = len;
            return 0;
        }
        scanned = r->recv_len;
        if (r->recv_len > CWIST_REDIS_LINE_MAX) return -EPROTO;
        int rc = redis_fill_deadline(r, deadline);
        if (rc != 0) return rc;
    }
}

/** Copy exactly @p len payload bytes into @p out before @p deadline. */
static int redis_read_exact(cwist_redis_t *r, char *out, size_t len, uint64_t deadline) {
    size_t got = 0;
    while (got < len) {
        if (r->recv_len == 0) {
            int rc = redis_fill_deadline(r, deadline);
            if (rc != 0) return rc;
        }
        size_t take = r->recv_len < len - got ? r->recv_len : len - got;
        memcpy(out + got, r->recv_buf, take);
        redis_consume(r, take);
        got += take;
    }
    return 0;
}

/** Strict RESP integer: optional '-', then 1+ decimal digits, no overflow. */
static bool redis_parse_ll(const char *s, size_t n, long long *out) {
    size_t i = 0;
    bool neg = n > 0 && s[0] == '-';
    if (neg) i = 1;
    if (i >= n) return false;
    unsigned long long limit =
        neg ? (unsigned long long)LLONG_MAX + 1u : (unsigned long long)LLONG_MAX;
    unsigned long long v = 0;
    for (; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        unsigned d = (unsigned)(s[i] - '0');
        if (v > (limit - d) / 10u) return false;
        v = v * 10u + d;
    }
    if (!neg)
        *out = (long long)v;
    else if (v == (unsigned long long)LLONG_MAX + 1u)
        *out = LLONG_MIN;
    else
        *out = -(long long)v;
    return true;
}

/** Close a pooled connection's socket so no later caller can read a stale or
 * partial reply from it. The handle stays in its slot with fd == -1 and is
 * reconnected (to the cached peer) by the next user. */
static void redis_conn_discard(cwist_redis_t *r) {
    pthread_mutex_lock(&r->fd_mtx);
    int fd = atomic_exchange_explicit(&r->fd, -1, memory_order_acq_rel);
    if (fd >= 0) {
        (void)shutdown(fd, SHUT_RDWR);
        close(fd);
    }
    pthread_mutex_unlock(&r->fd_mtx);
    r->recv_len = 0;
    r->poisoned = false;
    r->applied_gen = 0;
}

static int redis_pool_apply_session(cwist_redis_pool_t *pool, cwist_redis_t *r, uint64_t deadline);

/** True when an idle connection is not in a clean request state: bytes are
 * pending (an unsolicited/late reply) or the peer hung up/errored. */
static bool redis_conn_unclean(const cwist_redis_t *r) {
    if (r->recv_len != 0) return true;
    struct pollfd p = {.fd = r->fd, .events = POLLIN, .revents = 0};
    int n;
    do {
        n = poll(&p, 1, 0);
    } while (n < 0 && errno == EINTR);
    return n != 0;
}

/** Open a new socket to the pool's cached peer address (no DNS), bounded by
 * @p deadline, and install it in @p r. The socket is left in blocking mode
 * so the legacy APIs keep working on it. Replays configured pool AUTH/SELECT.
 * @return 0, -ETIMEDOUT, or -EIO (no cached peer, socket/connect failure). */
static int redis_reconnect(cwist_redis_pool_t *pool, cwist_redis_t *r, uint64_t deadline) {
    if (pool->peer_len == 0) return -EIO;
    int fd = socket(pool->peer.ss_family, SOCK_STREAM, 0);
    if (fd < 0) return -EIO;
    int rc = -EIO;
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) goto out;
    if (connect(fd, (const struct sockaddr *)&pool->peer, pool->peer_len) != 0) {
        if (errno != EINPROGRESS && errno != EINTR) goto out;
        rc = redis_wait_fd(fd, POLLOUT, deadline);
        if (rc != 0) goto out;
        rc = -EIO;
        int soerr = 0;
        socklen_t sl = sizeof(soerr);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) != 0 || soerr != 0) goto out;
    }
    if (fcntl(fd, F_SETFL, flags) != 0 || redis_set_io_timeouts(fd) != 0) goto out;
    pthread_mutex_lock(&r->fd_mtx);
    atomic_store_explicit(&r->fd, fd, memory_order_release);
    pthread_mutex_unlock(&r->fd_mtx);
    r->recv_len = 0;
    r->poisoned = false;
    r->applied_gen = 0;
    rc = redis_pool_apply_session(pool, r, deadline);
    if (rc != 0) {
        redis_conn_discard(r);
        return rc;
    }
    return 0;
out:
    close(fd);
    return rc;
}

/* --- RESP2 helpers ------------------------------------------------------ */

void cwist_redis_reply_free(cwist_redis_reply_t *reply);

/** Append one RESP2 bulk string ("$<len>\r\n<payload>\r\n") to a frame being
 * built. A NULL @p s is encoded as an empty string.
 * @return 0 on success, -1 on allocation failure. */
static int write_bulk_string(cwist_sstring *out, const char *s) {
    char prefix[32];
    size_t len = s ? strlen(s) : 0;
    snprintf(prefix, sizeof(prefix), "$%zu\r\n", len);
    cwist_error_t err = cwist_sstring_append(out, prefix);
    if (!cwist_error_is_ok(&err)) {
        cwist_error_dispose(&err);
        return -1;
    }
    cwist_error_dispose(&err);
    if (len) {
        err = cwist_sstring_append(out, s);
        if (!cwist_error_is_ok(&err)) {
            cwist_error_dispose(&err);
            return -1;
        }
        cwist_error_dispose(&err);
    }
    err = cwist_sstring_append(out, "\r\n");
    if (!cwist_error_is_ok(&err)) {
        cwist_error_dispose(&err);
        return -1;
    }
    cwist_error_dispose(&err);
    return 0;
}

#define WRITE_BULK_OR_FAIL(out, value)                 \
    do {                                               \
        if (write_bulk_string(out, value) != 0) {      \
            cwist_sstring_destroy(out);                \
            return redis_fail(-ENOMEM);                \
        }                                              \
    } while (0)

#define APPEND_OR_FAIL(out, value)                              \
    do {                                                        \
        cwist_error_t append_err = cwist_sstring_append(out, value); \
        if (!cwist_error_is_ok(&append_err)) {                  \
            cwist_error_dispose(&append_err);                   \
            cwist_sstring_destroy(out);                         \
            return redis_fail(-ENOMEM);                         \
        }                                                       \
        cwist_error_dispose(&append_err);                       \
    } while (0)

/** Flatten a reply tree into the legacy out_value/out_len contract.
 * @return true on success, false on allocation failure (leaving *out_value NULL
 *         and *out_len 0). */
static bool flatten_reply(const cwist_redis_reply_t *tree, char **out_value, size_t *out_len) {
    if (out_value) *out_value = NULL;
    if (out_len) *out_len = 0;
    if (!tree) return true;
    if ((tree->type == '+' || tree->type == ':') && tree->str) {
        if (out_value) {
            char *dup = cwist_strdup(tree->str);
            if (!dup) return false;
            *out_value = dup;
        }
        if (out_len) *out_len = strlen(tree->str);
    } else if (tree->type == '$' && tree->str) {
        if (out_value) {
            char *buf = cwist_alloc(tree->len + 1);
            if (!buf) return false;
            memcpy(buf, tree->str, tree->len);
            buf[tree->len] = '\0';
            *out_value = buf;
        }
        if (out_len) *out_len = tree->len;
    }
    return true;
}

typedef struct {
    size_t nodes;
    size_t payload;
} redis_resp_budget_t;

/** Recursive RESP2 reply parser with cumulative node and payload budgets. On
 * any failure the partially built tree is freed and *@p out is NULL. */
static cwist_error_t redis_read_resp_budget(cwist_redis_t *r, int depth,
                                            redis_resp_budget_t *budget,
                                            cwist_redis_reply_t **out) {
    char line[CWIST_REDIS_LINE_MAX];
    if (budget->nodes > CWIST_REDIS_MAX_REPLY_NODES) {
        *out = NULL;
        return redis_fail(-EPROTO);
    }
    cwist_redis_reply_t *node = cwist_alloc(sizeof(*node));
    if (!node) {
        *out = NULL;
        return redis_fail(-ENOMEM);
    }
    *out = node;
    size_t line_len = 0;
    if (redis_recv_line(r, line, sizeof(line), &line_len) != 0 || line_len == 0) goto fail;
    size_t slen = line_len - 1;
    node->type = line[0];

    switch (line[0]) {
        case '+': /* simple string */
        case '-': { /* error */
            if (slen > CWIST_REDIS_MAX_REPLY_PAYLOAD - budget->payload) goto fail;
            budget->payload += slen;
            node->str = cwist_strndup(line + 1, slen);
            if (!node->str) goto fail;
            node->len = slen;
            /* Legacy behavior: a '-' reply is signalled through the reply
             * tree (type '-') with a zeroed error value. */
            return (line[0] == '-')
                       ? make_error(CWIST_ERR_INT16)
                       : (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = 0};
        }

        case ':': { /* integer */
            long long v = 0;
            if (!redis_parse_ll(line + 1, slen, &v)) goto fail;
            if (slen > CWIST_REDIS_MAX_REPLY_PAYLOAD - budget->payload) goto fail;
            budget->payload += slen;
            node->str = cwist_strndup(line + 1, slen);
            if (!node->str) goto fail;
            node->len = slen;
            node->integer = v;
            return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = 0};
        }

        case '$': { /* bulk string */
            long long blen = 0;
            if (!redis_parse_ll(line + 1, slen, &blen)) goto fail;
            if (blen == -1) {
                node->integer = -1;
                return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = 0};
            }
            if (blen < -1) goto fail;
            /* Guard against a rogue/malicious server advertising a huge bulk
             * string that would exhaust memory before we read a single byte. */
            if (blen > CWIST_REDIS_MAX_BULK_BYTES) goto fail;
            if ((size_t)blen > CWIST_REDIS_MAX_REPLY_PAYLOAD - budget->payload) goto fail;
            budget->payload += (size_t)blen;
            char *buf = cwist_alloc((size_t)blen + 1);
            if (!buf) goto fail;
            if (redis_recv_bytes(r, buf, (size_t)blen) != 0) {
                cwist_free(buf);
                goto fail;
            }
            buf[blen] = '\0';
            /* consume trailing \r\n */
            char crlf[2];
            if (redis_recv_bytes(r, crlf, 2) != 0 || crlf[0] != '\r' || crlf[1] != '\n') {
                cwist_free(buf);
                goto fail;
            }
            node->str = buf;
            node->len = (size_t)blen;
            node->integer = blen;
            return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = 0};
        }

        case '*': { /* array */
            if (depth >= CWIST_REDIS_MAX_REPLY_DEPTH) goto fail;
            long long count = 0;
            if (!redis_parse_ll(line + 1, slen, &count) || count < -1 ||
                count > CWIST_REDIS_MAX_REPLY_ELEMENTS)
                goto fail;
            if (count > 0 && (unsigned long long)count > CWIST_REDIS_MAX_REPLY_NODES - budget->nodes)
                goto fail;
            node->integer = count;
            node->elements = 0;
            if (count > 0) {
                /* Reserve all declared child slots against the cumulative node
                 * budget before allocating, and grow the pointer array lazily so
                 * truncated huge arrays never cause memory/teardown DoS. */
                budget->nodes += (size_t)count;
                size_t target = (size_t)count;
                size_t cap = target < 64 ? target : 64;
                node->element = cwist_alloc_array(cap, sizeof(*node->element));
                if (!node->element) goto fail;
                for (size_t i = 0; i < target; i++) {
                    if (i == cap) {
                        size_t next_cap = (cap > target / 2) ? target : cap * 2;
                        cwist_redis_reply_t **grown =
                            cwist_realloc(node->element, next_cap * sizeof(*node->element));
                        if (!grown) goto fail;
                        node->element = grown;
                        cap = next_cap;
                    }
                    node->element[i] = NULL;
                    node->elements = i + 1;
                    cwist_error_t e = redis_read_resp_budget(r, depth + 1, budget, &node->element[i]);
                    if (e.error.err_i16 != 0) goto fail;
                }
            }
            return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = 0};
        }

        default: goto fail;
    }

fail:
    cwist_redis_reply_free(*out);
    *out = NULL;
    return redis_fail(-EIO);
}

/** Recursive RESP2 reply parser: builds a cwist_redis_reply_t tree. On any
 * failure the partially built tree is freed and *@p out is NULL. */
static cwist_error_t redis_read_resp(cwist_redis_t *r, int depth, cwist_redis_reply_t **out) {
    redis_resp_budget_t budget = {1, 0};
    return redis_read_resp_budget(r, depth, &budget, out);
}

/** Compatibility wrapper: flatten a reply tree into the legacy
 * out_value/out_len contract (arrays and errors yield NULL, like before). */
static cwist_error_t read_reply(cwist_redis_t *r, char **out_value, size_t *out_len,
                                char *out_type) {
    if (out_value) *out_value = NULL;
    if (out_len) *out_len = 0;
    cwist_redis_reply_t *tree = NULL;
    cwist_error_t err = redis_read_resp(r, 0, &tree);
    if (out_type) *out_type = tree ? (char)tree->type : '\0';
    if (err.error.err_i16 != 0 || !tree) {
        cwist_redis_reply_free(tree);
        return err;
    }
    char *value = NULL;
    size_t len = 0;
    if (!flatten_reply(tree, out_value ? &value : NULL, &len)) {
        cwist_redis_reply_free(tree);
        return redis_fail(-ENOMEM);
    }
    if (out_value) *out_value = value;
    if (out_len) *out_len = len;
    cwist_redis_reply_free(tree);
    return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = 0};
}

/** Recursively free a reply tree, including all child elements and string
 * payloads. Safe to call with NULL. */
void cwist_redis_reply_free(cwist_redis_reply_t *reply) {
    if (!reply) return;
    if (reply->element) {
        for (size_t i = 0; i < reply->elements; i++) {
            cwist_redis_reply_free(reply->element[i]);
        }
        cwist_free(reply->element);
    }
    cwist_free(reply->str);
    cwist_free(reply);
}

/** Send a pre-built RESP frame and read the raw reply tree, holding the
 * connection mutex for the whole request/reply pair so concurrent callers
 * cannot consume each other's replies.
 * @return Error value; on success *@p out_tree holds the reply tree (which the
 *         caller must free with cwist_redis_reply_free()). */
static cwist_error_t redis_command_frame_tree(cwist_redis_t *r, const char *frame, size_t frame_len,
                                              cwist_redis_reply_t **out_tree) {
    if (!r || !frame) return redis_fail(-EINVAL);
    if (out_tree) *out_tree = NULL;
    /* A request/reply pair must be serialized as one critical section.  Keeping
     * send and receive separate allows two callers to consume each other's
     * replies on the same connection. */
    pthread_mutex_lock(&r->mtx);
    cwist_error_t err;
    if (r->fd < 0 || r->poisoned) {
        err = redis_fail(-EIO);
    } else {
        err = redis_send_all(r->fd, frame, frame_len) == 0
                  ? redis_read_resp(r, 0, out_tree)
                  : redis_fail(-EIO);
        if (!cwist_error_is_ok(&err) || r->recv_len != 0) {
            if (r->pooled)
                redis_conn_discard(r);
            else
                r->poisoned = true;
        }
    }
    pthread_mutex_unlock(&r->mtx);
    return err;
}

/** Send a pre-built RESP frame and flatten the reply into the legacy
 * out_value/out_len contract (arrays and errors yield NULL).
 * @return Error value; on success *@p out_value (if requested) is a
 *         heap-allocated value the caller must free. */
static cwist_error_t redis_command_frame_mode(cwist_redis_t *r, const char *frame,
                                              size_t frame_len, char **out_value, size_t *out_len,
                                              bool error_reply_fails) {
    cwist_redis_reply_t *tree = NULL;
    cwist_error_t err = redis_command_frame_tree(r, frame, frame_len, &tree);
    if (cwist_error_is_ok(&err) && tree && tree->type == '-' && error_reply_fails)
        err = redis_fail(-EPROTO);
    if (err.error.err_i16 != 0 || !tree) {
        cwist_redis_reply_free(tree);
        if (out_value) *out_value = NULL;
        if (out_len) *out_len = 0;
        return err;
    }
    char *value = NULL;
    size_t len = 0;
    if (!flatten_reply(tree, out_value ? &value : NULL, &len)) {
        cwist_redis_reply_free(tree);
        if (out_value) *out_value = NULL;
        if (out_len) *out_len = 0;
        return redis_fail(-ENOMEM);
    }
    if (out_value) *out_value = value;
    if (out_len) *out_len = len;
    cwist_redis_reply_free(tree);
    return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = 0};
}

/** Legacy flattening: a Redis '-' error reply comes back as success with a
 * NULL value. cwist_redis_command() and cwist_redis_command_argv() keep it. */
static cwist_error_t redis_command_frame(cwist_redis_t *r, const char *frame, size_t frame_len,
                                         char **out_value, size_t *out_len) {
    return redis_command_frame_mode(r, frame, frame_len, out_value, out_len, false);
}

/** For the typed helpers (AUTH, SELECT, GET, SET, ...): a Redis '-' error
 * reply is a failure (-EPROTO), because the caller has no reply to inspect. */
static cwist_error_t redis_typed_command(cwist_redis_t *r, const char *cmd, char **out) {
    if (!r || !cmd) return redis_fail(-EINVAL);
    char *value = NULL;
    cwist_error_t err = redis_command_frame_mode(r, cmd, strlen(cmd), &value, NULL, true);
    if (out)
        *out = value;
    else
        cwist_free(value);
    return err;
}

/**
 * @brief Append to a RESP frame being built. A failed allocation is
 *        reported on the JSON error channel, where err_i8 stays 0, so the
 *        result is checked with cwist_error_is_ok() and then released;
 *        otherwise a truncated command would be sent to the server.
 */
static bool redis_frame_append(cwist_sstring *frame, const void *data, size_t len) {
    cwist_error_t err = cwist_sstring_append_len(frame, (const char *)data, len);
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    return ok;
}

/** Build a RESP2 frame from an argv array, send it, and return the raw reply
 * tree. Unlike the legacy string API, a Redis '-' error reply is surfaced as
 * a failure (-EPROTO); *@p reply then holds the '-' node with the error text.
 * @param r Connection handle.
 * @param argc Number of command arguments.
 * @param argv Argument pointers.
 * @param argv_lens Length of each argument in bytes.
 * @param reply Out: reply tree on success or on a Redis error reply (caller
 *        frees); NULL on every other failure.
 * @return Error value indicating success or failure. */
cwist_error_t cwist_redis_command_argv_reply(cwist_redis_t *r, size_t argc, const void *const *argv,
                                             const size_t *argv_lens, cwist_redis_reply_t **reply) {
    if (!r || !argc || !argv || !argv_lens || !reply) return redis_fail(-EINVAL);
    *reply = NULL;
    cwist_sstring *frame = cwist_sstring_create();
    if (!frame) return redis_fail(-ENOMEM);
    char count[32];
    snprintf(count, sizeof(count), "*%zu\r\n", argc);
    if (!redis_frame_append(frame, count, strlen(count))) goto fail;
    for (size_t i = 0; i < argc; ++i) {
        if (!argv[i] && argv_lens[i]) goto fail;
        char len[32];
        snprintf(len, sizeof(len), "$%zu\r\n", argv_lens[i]);
        if (!redis_frame_append(frame, len, strlen(len)) ||
            (argv_lens[i] && !redis_frame_append(frame, argv[i], argv_lens[i])) ||
            !redis_frame_append(frame, "\r\n", 2))
            goto fail;
    }
    cwist_error_t err = redis_command_frame_tree(r, frame->data, frame->size, reply);
    cwist_sstring_destroy(frame);
    /* Unlike the legacy string API, surface Redis '-' error replies as
     * failure so callers can tell a server error from an empty array. The
     * tree stays with the caller: it holds the server's error text. */
    if (cwist_error_is_ok(&err) && *reply && (*reply)->type == '-') return redis_fail(-EPROTO);
    return err;
fail:
    cwist_sstring_destroy(frame);
    return redis_fail(-ENOMEM);
}

/* --- Connection lifecycle ----------------------------------------------- */

/** Open a TCP connection to a Redis server and allocate the client handle.
 * @param host Server host name or IPv4 address.
 * @param port Server port.
 * @return New connection handle on success, NULL on connection or allocation
 *         failure. */
cwist_redis_t *cwist_redis_connect(const char *host, int port) {
    if (!host || port <= 0 || port > 65535) return NULL;
    int fd = redis_open_socket(host, port);
    if (fd < 0) return NULL;

    cwist_redis_t *r = cwist_alloc(sizeof(*r));
    if (!r) {
        close(fd);
        return NULL;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(r);
    atomic_init(&r->fd, fd);
    r->host = cwist_strdup(host);
    if (r->host && cwist_full_gc_enabled()) cwist_gc_scope_disown(r->host);
    r->port = port;
    r->recv_len = 0;
    atomic_init(&r->closing, 0);
    atomic_init(&r->sub_active, 0);
    r->sub_close_deferred = false;
    r->pooled = false;
    r->poisoned = false;
    r->applied_gen = 0;
    pthread_mutex_init(&r->mtx, NULL);
    pthread_mutex_init(&r->fd_mtx, NULL);
    return r;
}

int cwist_redis_set_timeout_ms(cwist_redis_t *r, int timeout_ms) {
    if (!r || timeout_ms <= 0) return -1;
    struct timeval timeout = {
        .tv_sec = timeout_ms / 1000,
        .tv_usec = (timeout_ms % 1000) * 1000,
    };
    pthread_mutex_lock(&r->mtx);
    int fd = atomic_load_explicit(&r->fd, memory_order_acquire);
    int rc = 0;
    if (fd < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0)
        rc = -1;
    pthread_mutex_unlock(&r->mtx);
    return rc;
}

/** Close a connection and free the handle. Shuts the socket down first to wake
 * a subscriber blocked in recv; this is the documented way to stop
 * cwist_redis_subscribe(). Safe to call with NULL. */
/* Close the socket and free the handle. The caller holds no lock. */
static void redis_release(cwist_redis_t *r) {
    pthread_mutex_lock(&r->mtx);
    pthread_mutex_lock(&r->fd_mtx);
    int fd = atomic_exchange_explicit(&r->fd, -1, memory_order_acq_rel);
    if (fd >= 0) {
        close(fd);
    }
    pthread_mutex_unlock(&r->fd_mtx);
    pthread_mutex_unlock(&r->mtx);
    cwist_free(r->host);
    pthread_mutex_destroy(&r->fd_mtx);
    pthread_mutex_destroy(&r->mtx);
    cwist_free(r);
}

void cwist_redis_close(cwist_redis_t *r) {
    if (!r || atomic_exchange(&r->closing, 1)) return;
    pthread_mutex_lock(&r->fd_mtx);
    int fd = atomic_load_explicit(&r->fd, memory_order_acquire);
    if (fd >= 0) (void)shutdown(fd, SHUT_RDWR);
    pthread_mutex_unlock(&r->fd_mtx);
    /* Called from the subscribe callback of this handle: the message loop
     * still runs on this thread and holds the mutex. It frees the handle
     * when it exits. */
    if (atomic_load(&r->sub_active) && pthread_equal(pthread_self(), r->sub_thread)) {
        r->sub_close_deferred = true;
        return;
    }
    /* A subscribe loop on another thread holds the mutex until the shutdown
     * above ends it; redis_release() waits for it. */
    redis_release(r);
}

/* --- Command helpers ---------------------------------------------------- */

/** Send a command given as text and return the flattened first-payload
 * reply. Plain text such as "GET foo" is an inline command and needs a line
 * terminator before the server answers, so CRLF is appended unless @p cmd
 * already ends in a newline (a terminated line or a RESP frame), which is
 * sent as written.
 * @param r Connection handle.
 * @param cmd Inline command text or a full RESP-encoded command.
 * @param out Optional out: heap-allocated reply value (caller frees); freed
 *        internally when NULL.
 * @return Error value indicating success or failure; -EINVAL for an empty
 *         or blank command, which no server answers. */
cwist_error_t cwist_redis_command(cwist_redis_t *r, const char *cmd, char **out) {
    if (out) *out = NULL;
    if (!r || !cmd) return redis_fail(-EINVAL);
    size_t len = strlen(cmd);
    size_t blank = strspn(cmd, " \t\r\n");
    if (blank == len) return redis_fail(-EINVAL);
    char *line = NULL;
    if (cmd[len - 1] != '\n') {
        line = cwist_alloc(len + 3);
        if (!line) return redis_fail(-ENOMEM);
        memcpy(line, cmd, len);
        memcpy(line + len, "\r\n", 3);
        cmd = line;
        len += 2;
    }
    char *value = NULL;
    cwist_error_t err = redis_command_frame(r, cmd, len, &value, NULL);
    cwist_free(line);
    if (out)
        *out = value;
    else
        cwist_free(value);
    return err;
}

/** Build a RESP2 frame from an argv array, send it, and return the flattened
 * first-payload reply with its length.
 * @param r Connection handle.
 * @param argc Number of command arguments.
 * @param argv Argument pointers.
 * @param argv_lens Length of each argument in bytes.
 * @param out Optional out: heap-allocated reply value (caller frees).
 * @param out_len Optional out: reply length in bytes.
 * @return Error value indicating success or failure. */
cwist_error_t cwist_redis_command_argv(cwist_redis_t *r, size_t argc, const void *const *argv,
                                       const size_t *argv_lens, char **out, size_t *out_len) {
    if (!r || !argc || !argv || !argv_lens) return redis_fail(-EINVAL);
    if (out) *out = NULL;
    if (out_len) *out_len = 0;
    cwist_sstring *frame = cwist_sstring_create();
    if (!frame) return redis_fail(-ENOMEM);
    char count[32];
    snprintf(count, sizeof(count), "*%zu\r\n", argc);
    if (!redis_frame_append(frame, count, strlen(count))) goto fail;
    for (size_t i = 0; i < argc; ++i) {
        if (!argv[i] && argv_lens[i]) goto fail;
        char len[32];
        snprintf(len, sizeof(len), "$%zu\r\n", argv_lens[i]);
        if (!redis_frame_append(frame, len, strlen(len)) ||
            (argv_lens[i] && !redis_frame_append(frame, argv[i], argv_lens[i])) ||
            !redis_frame_append(frame, "\r\n", 2))
            goto fail;
    }
    char *value = NULL;
    cwist_error_t err = redis_command_frame(r, frame->data, frame->size, &value, out_len);
    cwist_sstring_destroy(frame);
    if (out)
        *out = value;
    else
        cwist_free(value);
    return err;
fail:
    cwist_sstring_destroy(frame);
    return redis_fail(-ENOMEM);
}

/** Authenticate against the server with ACL-style (username, password) or
 * legacy (password-only) AUTH.
 * @param r Connection handle.
 * @param username Optional ACL username; NULL selects password-only AUTH.
 * @param password Password (required).
 * @return Error value indicating success or failure. */
static bool redis_sockaddr_is_loopback(const struct sockaddr_storage *peer, socklen_t peer_len) {
    if (!peer || peer_len == 0) return false;
    if (peer->ss_family == AF_INET)
        return ntohl(((const struct sockaddr_in *)peer)->sin_addr.s_addr) == INADDR_LOOPBACK;
    if (peer->ss_family == AF_INET6)
        return IN6_IS_ADDR_LOOPBACK(&((const struct sockaddr_in6 *)peer)->sin6_addr);
    return false;
}

static bool redis_peer_is_loopback(const cwist_redis_t *r) {
    struct sockaddr_storage peer;
    socklen_t peer_len = sizeof(peer);
    int fd = atomic_load_explicit(&r->fd, memory_order_acquire);
    if (fd < 0 || getpeername(fd, (struct sockaddr *)&peer, &peer_len) != 0) return false;
    return redis_sockaddr_is_loopback(&peer, peer_len);
}

static int redis_frame_size(size_t argc, const void *const *argv, const size_t *argv_lens,
                            size_t *out);

cwist_error_t cwist_redis_auth(cwist_redis_t *r, const char *username, const char *password) {
    if (!r || !password) return redis_fail(-EINVAL);
    const char *allow_insecure = getenv("CWIST_REDIS_ALLOW_INSECURE_AUTH");
    if (!redis_peer_is_loopback(r) && (!allow_insecure || strcmp(allow_insecure, "1") != 0)) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -EPERM;
        return err;
    }
    const void *args[3];
    size_t lengths[3];
    size_t argc = 0;
    if (username) {
        args[0] = "AUTH";
        args[1] = username;
        args[2] = password;
        lengths[0] = 4;
        lengths[1] = strlen(username);
        lengths[2] = strlen(password);
        argc = 3;
    } else {
        args[0] = "AUTH";
        args[1] = password;
        lengths[0] = 4;
        lengths[1] = strlen(password);
        argc = 2;
    }
    size_t frame_len = 0;
    int rc = redis_frame_size(argc, args, lengths, &frame_len);
    if (rc != 0) return redis_fail((int16_t)rc);
    char *frame = cwist_alloc(frame_len + 1);
    if (!frame) return redis_fail(-ENOMEM);
    rc = redis_frame_fill(frame, frame_len + 1, argc, args, lengths);
    if (rc != 0) {
        OPENSSL_cleanse(frame, frame_len + 1);
        cwist_free(frame);
        return redis_fail((int16_t)rc);
    }
    cwist_redis_reply_t *reply = NULL;
    cwist_error_t err = redis_command_frame_tree(r, frame, frame_len, &reply);
    OPENSSL_cleanse(frame, frame_len + 1);
    cwist_free(frame);
    if (cwist_error_is_ok(&err) && reply && reply->type == '-') err = redis_fail(-EPROTO);
    cwist_redis_reply_free(reply);
    return err;
}

/** Select the logical database for subsequent commands (SELECT).
 * @param r Connection handle.
 * @param database Database index.
 * @return Error value indicating success or failure. */
cwist_error_t cwist_redis_select(cwist_redis_t *r, unsigned int database) {
    char db[16];
    snprintf(db, sizeof(db), "%u", database);
    const void *args[] = {"SELECT", db};
    size_t lengths[] = {6, strlen(db)};
    cwist_redis_reply_t *reply = NULL;
    cwist_error_t err = cwist_redis_command_argv_reply(r, 2, args, lengths, &reply);
    cwist_redis_reply_free(reply);
    return err;
}

/** Fetch the value of a key (GET).
 * @param r Connection handle.
 * @param key Key to read.
 * @param out_value Out: heap-allocated value on success, NULL when the key is
 *        missing (caller frees).
 * @return Error value indicating success or failure. */
cwist_error_t cwist_redis_get(cwist_redis_t *r, const char *key, char **out_value) {
    if (out_value) *out_value = NULL;
    if (!r || !key || !out_value) return redis_fail(-EINVAL);
    cwist_sstring *cmd = cwist_sstring_create();
    if (!cmd) return redis_fail(-ENOMEM);
    APPEND_OR_FAIL(cmd, "*2\r\n");
    WRITE_BULK_OR_FAIL(cmd, "GET");
    WRITE_BULK_OR_FAIL(cmd, key);
    cwist_error_t err = redis_typed_command(r, cmd->data, out_value);
    cwist_sstring_destroy(cmd);
    return err;
}

/** Set the value of a key (SET).
 * @param r Connection handle.
 * @param key Key to write.
 * @param value Value to store.
 * @return Error value indicating success or failure. */
cwist_error_t cwist_redis_set(cwist_redis_t *r, const char *key, const char *value) {
    if (!r || !key || !value) return redis_fail(-EINVAL);
    cwist_sstring *cmd = cwist_sstring_create();
    if (!cmd) return redis_fail(-ENOMEM);
    APPEND_OR_FAIL(cmd, "*3\r\n");
    WRITE_BULK_OR_FAIL(cmd, "SET");
    WRITE_BULK_OR_FAIL(cmd, key);
    WRITE_BULK_OR_FAIL(cmd, value);
    char *out = NULL;
    cwist_error_t err = redis_typed_command(r, cmd->data, &out);
    cwist_free(out);
    cwist_sstring_destroy(cmd);
    return err;
}

/** Set the value of a key with a time-to-live (SETEX).
 * @param r Connection handle.
 * @param key Key to write.
 * @param value Value to store.
 * @param seconds TTL in seconds; must be positive.
 * @return Error value indicating success or failure. */
cwist_error_t cwist_redis_setex(cwist_redis_t *r, const char *key, const char *value, int seconds) {
    if (!r || !key || !value || seconds <= 0) return redis_fail(-EINVAL);
    cwist_sstring *cmd = cwist_sstring_create();
    if (!cmd) return redis_fail(-ENOMEM);
    APPEND_OR_FAIL(cmd, "*4\r\n");
    WRITE_BULK_OR_FAIL(cmd, "SETEX");
    WRITE_BULK_OR_FAIL(cmd, key);
    char sec[32];
    snprintf(sec, sizeof(sec), "%d", seconds);
    WRITE_BULK_OR_FAIL(cmd, sec);
    WRITE_BULK_OR_FAIL(cmd, value);
    char *out = NULL;
    cwist_error_t err = redis_typed_command(r, cmd->data, &out);
    cwist_free(out);
    cwist_sstring_destroy(cmd);
    return err;
}

/** Delete a key (DEL).
 * @param r Connection handle.
 * @param key Key to delete.
 * @return Error value indicating success or failure. */
cwist_error_t cwist_redis_del(cwist_redis_t *r, const char *key) {
    if (!r || !key) return redis_fail(-EINVAL);
    cwist_sstring *cmd = cwist_sstring_create();
    if (!cmd) return redis_fail(-ENOMEM);
    APPEND_OR_FAIL(cmd, "*2\r\n");
    WRITE_BULK_OR_FAIL(cmd, "DEL");
    WRITE_BULK_OR_FAIL(cmd, key);
    char *out = NULL;
    cwist_error_t err = redis_typed_command(r, cmd->data, &out);
    cwist_free(out);
    cwist_sstring_destroy(cmd);
    return err;
}

/** Set a key's time-to-live in seconds (EXPIRE).
 * @param r Connection handle.
 * @param key Key to expire.
 * @param seconds TTL in seconds; must be positive.
 * @return Error value indicating success or failure. */
cwist_error_t cwist_redis_expire(cwist_redis_t *r, const char *key, int seconds) {
    if (!r || !key || seconds <= 0) return redis_fail(-EINVAL);
    cwist_sstring *cmd = cwist_sstring_create();
    if (!cmd) return redis_fail(-ENOMEM);
    APPEND_OR_FAIL(cmd, "*3\r\n");
    WRITE_BULK_OR_FAIL(cmd, "EXPIRE");
    WRITE_BULK_OR_FAIL(cmd, key);
    char sec[32];
    snprintf(sec, sizeof(sec), "%d", seconds);
    WRITE_BULK_OR_FAIL(cmd, sec);
    char *out = NULL;
    cwist_error_t err = redis_typed_command(r, cmd->data, &out);
    cwist_free(out);
    cwist_sstring_destroy(cmd);
    return err;
}

/** Publish a message to a channel (PUBLISH).
 * @param r Connection handle.
 * @param channel Channel to publish to.
 * @param message Message payload.
 * @return Error value indicating success or failure. */
cwist_error_t cwist_redis_publish(cwist_redis_t *r, const char *channel, const char *message) {
    if (!r || !channel || !message) return redis_fail(-EINVAL);
    cwist_sstring *cmd = cwist_sstring_create();
    if (!cmd) return redis_fail(-ENOMEM);
    APPEND_OR_FAIL(cmd, "*3\r\n");
    WRITE_BULK_OR_FAIL(cmd, "PUBLISH");
    WRITE_BULK_OR_FAIL(cmd, channel);
    WRITE_BULK_OR_FAIL(cmd, message);
    char *out = NULL;
    cwist_error_t err = redis_typed_command(r, cmd->data, &out);
    cwist_free(out);
    cwist_sstring_destroy(cmd);
    return err;
}

/* --- Pub/Sub ------------------------------------------------------------ */

/** Subscribe to channels and run a blocking message loop, invoking the
 * callback for each incoming message.
 * @param r Connection handle.
 * @param channels NULL-terminated list of channel names.
 * @param cb Callback invoked as cb(channel, message, ctx) per message.
 * @param ctx Opaque pointer passed through to the callback.
 * @return Zero error value; the loop ends when the connection is shut down
 *         (see cwist_redis_close()). */
cwist_error_t cwist_redis_subscribe(cwist_redis_t *r, const char **channels, cwist_redis_msg_cb cb,
                                    void *ctx) {
    if (!r || !channels || !channels[0] || !cb) return redis_fail(-EINVAL);

    cwist_sstring *cmd = cwist_sstring_create();
    if (!cmd) return redis_fail(-ENOMEM);
    size_t count = 0;
    while (channels[count]) count++;
    char prefix[32];
    snprintf(prefix, sizeof(prefix), "*%zu\r\n", count + 1);
    APPEND_OR_FAIL(cmd, prefix);
    WRITE_BULK_OR_FAIL(cmd, "SUBSCRIBE");
    for (size_t i = 0; i < count; i++) {
        WRITE_BULK_OR_FAIL(cmd, channels[i]);
    }
    cwist_error_t err = (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = 0};
    pthread_mutex_lock(&r->mtx);
    if (atomic_load(&r->closing) || r->fd < 0 || r->poisoned) {
        pthread_mutex_unlock(&r->mtx);
        cwist_sstring_destroy(cmd);
        return redis_fail(-EIO);
    }
    r->sub_thread = pthread_self();
    atomic_store(&r->sub_active, 1);

    bool sub_failed = false;
    struct timeval saved_rcvtimeo = {0, 0};
    bool restore_rcvtimeo = false;
    if (redis_send_all(atomic_load_explicit(&r->fd, memory_order_relaxed), cmd->data,
                       strlen(cmd->data)) != 0) {
        cwist_sstring_destroy(cmd);
        err = redis_fail(-EIO);
        sub_failed = true;
        goto done;
    }
    cwist_sstring_destroy(cmd);

    /* Consume subscription confirmations while holding r->mtx so a concurrent
     * cwist_redis_close() waits for this thread to finish instead of freeing r. */
    for (size_t i = 0; i < count; i++) {
        char *out = NULL;
        char rtype = '\0';
        err = read_reply(r, &out, NULL, &rtype);
        cwist_free(out);
        if (err.error.err_i16 != 0) {
            sub_failed = true;
            goto done;
        }
        if (rtype == '-' || rtype != '*') {
            err = redis_fail(-EPROTO);
            sub_failed = true;
            goto done;
        }
    }

    /* Clear SO_RCVTIMEO for the long-lived Pub/Sub message loop so idle
     * subscriptions do not exit and poison the connection after 30s (#1864). */
    int sub_fd = atomic_load_explicit(&r->fd, memory_order_relaxed);
    socklen_t saved_rcvtimeo_len = sizeof(saved_rcvtimeo);
    if (sub_fd >= 0 &&
        getsockopt(sub_fd, SOL_SOCKET, SO_RCVTIMEO, &saved_rcvtimeo, &saved_rcvtimeo_len) == 0) {
        struct timeval no_timeout = {0, 0};
        if (setsockopt(sub_fd, SOL_SOCKET, SO_RCVTIMEO, &no_timeout, sizeof(no_timeout)) == 0) {
            restore_rcvtimeo = true;
        }
    }

    /* Blocking read loop for messages. The loop keeps holding the connection
     * mutex: cwist_redis_close() from another thread shuts the socket down,
     * then waits for this mutex before it frees the handle. Nothing touches
     * @p r after the unlock. */
    err = (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = 0};
    /* A closed handle delivers nothing more, buffered messages included. */
    while (!atomic_load(&r->closing)) {
        if (r->recv_len == 0) {
            int fd = atomic_load_explicit(&r->fd, memory_order_relaxed);
            if (fd < 0) {
                if (!atomic_load(&r->closing)) err = redis_fail(-EIO);
                sub_failed = true;
                break;
            }
            struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
            int prc = poll(&pfd, 1, 200);
            if (prc == 0) continue;
            if (prc < 0) {
                if (errno == EINTR) continue;
                if (!atomic_load(&r->closing)) err = redis_fail(-EIO);
                sub_failed = true;
                break;
            }
            if (atomic_load(&r->closing)) break;
        }
        char line[CWIST_REDIS_LINE_MAX];
        size_t line_len = 0;
        if (redis_recv_line(r, line, sizeof(line), &line_len) != 0) {
            if (!atomic_load(&r->closing) && (errno == EAGAIN || errno == EWOULDBLOCK) &&
                r->recv_len == 0) {
                continue;
            }
            if (!atomic_load(&r->closing)) err = redis_fail(-EIO);
            sub_failed = true;
            break;
        }
        if (line_len == 0 || line[0] != '*') {
            if (!atomic_load(&r->closing)) err = redis_fail(-EPROTO);
            sub_failed = true;
            break;
        }
        long long arr_count = 0;
        if (!redis_parse_ll(line + 1, line_len - 1, &arr_count) || arr_count < 3 ||
            arr_count > CWIST_REDIS_MAX_REPLY_ELEMENTS) {
            if (!atomic_load(&r->closing)) err = redis_fail(-EPROTO);
            sub_failed = true;
            break;
        }

        char *type = NULL;
        char *channel = NULL;
        char *message = NULL;
        bool read_failed = false;
        cwist_error_t read_err = redis_fail(-EIO);
        for (long long i = 0; i < arr_count; i++) {
            char *item = NULL;
            cwist_error_t item_err = read_reply(r, &item, NULL, NULL);
            if (item_err.error.err_i16 != 0) {
                read_err = item_err;
                read_failed = true;
                break;
            }
            if (i == 0)
                type = item;
            else if (i == 1)
                channel = item;
            else if (i == 2)
                message = item;
            else
                cwist_free(item);
        }
        if (read_failed) {
            cwist_free(type);
            cwist_free(channel);
            cwist_free(message);
            if (!atomic_load(&r->closing)) err = read_err;
            sub_failed = true;
            break;
        }

        if (type && channel && message && strcmp(type, "message") == 0) cb(channel, message, ctx);
        cwist_free(type);
        cwist_free(channel);
        cwist_free(message);
    }

done:
    if (sub_failed && err.error.err_i16 == 0 && !atomic_load(&r->closing)) {
        err = redis_fail(-EIO);
    }
    if (restore_rcvtimeo) {
        int fd = atomic_load_explicit(&r->fd, memory_order_relaxed);
        if (fd >= 0 && !atomic_load(&r->closing)) {
            (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &saved_rcvtimeo, sizeof(saved_rcvtimeo));
        }
    }
    if (sub_failed || err.error.err_i16 != 0 || r->recv_len != 0) {
        if (r->pooled)
            redis_conn_discard(r);
        else
            r->poisoned = true;
    }
    atomic_store(&r->sub_active, 0);
    bool release = r->sub_close_deferred;
    pthread_mutex_unlock(&r->mtx);
    if (release) redis_release(r);
    return err;
}

/** Subscribe to channel patterns (PSUBSCRIBE) with binary-safe payload delivery. */
cwist_error_t cwist_redis_psubscribe(cwist_redis_t *r, const char **patterns, size_t count,
                                     cwist_redis_msg_bin_cb cb, void *user_data) {
    if (!r || !patterns || count == 0 || !cb) return redis_fail(-EINVAL);
    for (size_t i = 0; i < count; i++) {
        if (!patterns[i]) return redis_fail(-EINVAL);
    }

    cwist_sstring *cmd = cwist_sstring_create();
    if (!cmd) return redis_fail(-ENOMEM);
    char prefix[32];
    snprintf(prefix, sizeof(prefix), "*%zu\r\n", count + 1);
    APPEND_OR_FAIL(cmd, prefix);
    WRITE_BULK_OR_FAIL(cmd, "PSUBSCRIBE");
    for (size_t i = 0; i < count; i++) {
        WRITE_BULK_OR_FAIL(cmd, patterns[i]);
    }

    cwist_error_t err = (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = 0};
    pthread_mutex_lock(&r->mtx);
    if (atomic_load(&r->closing) || r->fd < 0 || r->poisoned) {
        pthread_mutex_unlock(&r->mtx);
        cwist_sstring_destroy(cmd);
        return redis_fail(-EIO);
    }
    r->sub_thread = pthread_self();
    atomic_store(&r->sub_active, 1);

    bool sub_failed = false;
    struct timeval saved_rcvtimeo = {0, 0};
    bool restore_rcvtimeo = false;
    if (redis_send_all(atomic_load_explicit(&r->fd, memory_order_relaxed), cmd->data, cmd->size) !=
        0) {
        cwist_sstring_destroy(cmd);
        err = redis_fail(-EIO);
        sub_failed = true;
        goto done;
    }
    cwist_sstring_destroy(cmd);

    for (size_t i = 0; i < count; i++) {
        char *out = NULL;
        char rtype = '\0';
        err = read_reply(r, &out, NULL, &rtype);
        cwist_free(out);
        if (err.error.err_i16 != 0) {
            sub_failed = true;
            goto done;
        }
        if (rtype == '-' || rtype != '*') {
            err = redis_fail(-EPROTO);
            sub_failed = true;
            goto done;
        }
    }

    int sub_fd = atomic_load_explicit(&r->fd, memory_order_relaxed);
    socklen_t saved_rcvtimeo_len = sizeof(saved_rcvtimeo);
    if (sub_fd >= 0 &&
        getsockopt(sub_fd, SOL_SOCKET, SO_RCVTIMEO, &saved_rcvtimeo, &saved_rcvtimeo_len) == 0) {
        struct timeval no_timeout = {0, 0};
        if (setsockopt(sub_fd, SOL_SOCKET, SO_RCVTIMEO, &no_timeout, sizeof(no_timeout)) == 0) {
            restore_rcvtimeo = true;
        }
    }

    err = (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = 0};
    while (!atomic_load(&r->closing)) {
        if (r->recv_len == 0) {
            int fd = atomic_load_explicit(&r->fd, memory_order_relaxed);
            if (fd < 0) {
                if (!atomic_load(&r->closing)) err = redis_fail(-EIO);
                sub_failed = true;
                break;
            }
            struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
            int prc = poll(&pfd, 1, 200);
            if (prc == 0) continue;
            if (prc < 0) {
                if (errno == EINTR) continue;
                if (!atomic_load(&r->closing)) err = redis_fail(-EIO);
                sub_failed = true;
                break;
            }
            if (atomic_load(&r->closing)) break;
        }
        char line[CWIST_REDIS_LINE_MAX];
        size_t line_len = 0;
        if (redis_recv_line(r, line, sizeof(line), &line_len) != 0) {
            if (!atomic_load(&r->closing) && (errno == EAGAIN || errno == EWOULDBLOCK) &&
                r->recv_len == 0) {
                continue;
            }
            if (!atomic_load(&r->closing)) err = redis_fail(-EIO);
            sub_failed = true;
            break;
        }
        if (line_len == 0 || line[0] != '*') {
            if (!atomic_load(&r->closing)) err = redis_fail(-EPROTO);
            sub_failed = true;
            break;
        }
        long long arr_count = 0;
        if (!redis_parse_ll(line + 1, line_len - 1, &arr_count) || arr_count < 3 ||
            arr_count > CWIST_REDIS_MAX_REPLY_ELEMENTS) {
            if (!atomic_load(&r->closing)) err = redis_fail(-EPROTO);
            sub_failed = true;
            break;
        }

        char *elems[4] = {NULL, NULL, NULL, NULL};
        size_t elem_lens[4] = {0, 0, 0, 0};
        bool read_failed = false;
        cwist_error_t read_err = redis_fail(-EIO);
        for (long long i = 0; i < arr_count; i++) {
            char *item = NULL;
            size_t item_len = 0;
            cwist_error_t item_err = read_reply(r, &item, &item_len, NULL);
            if (item_err.error.err_i16 != 0) {
                read_err = item_err;
                read_failed = true;
                break;
            }
            if (i < 4) {
                elems[i] = item;
                elem_lens[i] = item_len;
            } else {
                cwist_free(item);
            }
        }
        if (read_failed) {
            for (int i = 0; i < 4; i++) cwist_free(elems[i]);
            if (!atomic_load(&r->closing)) err = read_err;
            sub_failed = true;
            break;
        }

        if (elems[0] && strcmp(elems[0], "pmessage") == 0 && arr_count >= 4 && elems[2] &&
            elems[3]) {
            cb(elems[2], elems[3], elem_lens[3], user_data);
        } else if (elems[0] && strcmp(elems[0], "message") == 0 && arr_count >= 3 && elems[1] &&
                   elems[2]) {
            cb(elems[1], elems[2], elem_lens[2], user_data);
        }
        for (int i = 0; i < 4; i++) cwist_free(elems[i]);
    }

done:
    if (sub_failed && err.error.err_i16 == 0 && !atomic_load(&r->closing)) {
        err = redis_fail(-EIO);
    }
    if (restore_rcvtimeo) {
        int fd = atomic_load_explicit(&r->fd, memory_order_relaxed);
        if (fd >= 0 && !atomic_load(&r->closing)) {
            (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &saved_rcvtimeo, sizeof(saved_rcvtimeo));
        }
    }
    if (sub_failed || err.error.err_i16 != 0 || r->recv_len != 0) {
        if (r->pooled)
            redis_conn_discard(r);
        else
            r->poisoned = true;
    }
    atomic_store(&r->sub_active, 0);
    bool release = r->sub_close_deferred;
    pthread_mutex_unlock(&r->mtx);
    if (release) redis_release(r);
    return err;
}

/* --- Connection pool ---------------------------------------------------- */

/** Create a connection pool with max_conns pre-opened connections.
 * @param host Server host name or IPv4 address.
 * @param port Server port.
 * @param max_conns Number of connections to open; must be non-zero.
 * @return New pool handle on success, NULL on any connection or allocation
 *         failure (partial state is cleaned up). */
cwist_redis_pool_t *cwist_redis_pool_create(const char *host, int port, size_t max_conns) {
    if (!host || port <= 0 || port > 65535 || max_conns == 0) return NULL;

    cwist_redis_pool_t *pool = cwist_alloc(sizeof(*pool));
    if (!pool) return NULL;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(pool);
    pool->wake_rd = -1;
    pool->wake_wr = -1;
    pool->timed_waiters = 0;
    pool->waiters = 0;
    pool->destroying = false;
    pool->auth_password = NULL;
    pool->auth_password_len = 0;
    pool->db_index = 0;
    pool->has_db_index = false;
    pool->config_gen = 0;
    pool->host = cwist_strdup(host);
    if (pool->host && cwist_full_gc_enabled()) cwist_gc_scope_disown(pool->host);
    pool->port = port;
    pool->max_conns = max_conns;
    pool->conns = cwist_alloc_array(max_conns, sizeof(cwist_redis_t *));
    pool->available = cwist_alloc_array(max_conns, sizeof(bool));
    if (pool->conns && cwist_full_gc_enabled()) cwist_gc_scope_disown(pool->conns);
    if (pool->available && cwist_full_gc_enabled()) cwist_gc_scope_disown(pool->available);
    if (!pool->host || !pool->conns || !pool->available) goto fail;

    for (size_t i = 0; i < max_conns; i++) {
        pool->conns[i] = cwist_redis_connect(host, port);
        if (!pool->conns[i]) goto fail;
        pool->conns[i]->pooled = true;
        pool->available[i] = true;
    }

    /* Cache the resolved peer once so request-time reconnects need no DNS. */
    pool->peer_len = (socklen_t)sizeof(pool->peer);
    if (getpeername(atomic_load_explicit(&pool->conns[0]->fd, memory_order_relaxed),
                    (struct sockaddr *)&pool->peer, &pool->peer_len) != 0)
        pool->peer_len = 0;
    pool->owner_pid = getpid();

    int wake[2];
    if (pipe(wake) == 0) {
        bool ok = true;
        for (int i = 0; i < 2; i++) {
            int fl = fcntl(wake[i], F_GETFL, 0);
            ok = ok && fl >= 0 && fcntl(wake[i], F_SETFL, fl | O_NONBLOCK) == 0 &&
                 fcntl(wake[i], F_SETFD, FD_CLOEXEC) == 0;
        }
        if (ok) {
            pool->wake_rd = wake[0];
            pool->wake_wr = wake[1];
        } else {
            close(wake[0]);
            close(wake[1]);
        }
    }

    pthread_mutex_init(&pool->mtx, NULL);
    pthread_cond_init(&pool->cond, NULL);
    return pool;

fail:
    if (pool) {
        for (size_t i = 0; i < max_conns && pool->conns; i++) {
            if (pool->conns[i]) cwist_redis_close(pool->conns[i]);
        }
        if (pool->wake_rd >= 0) close(pool->wake_rd);
        if (pool->wake_wr >= 0) close(pool->wake_wr);
        cwist_free(pool->conns);
        cwist_free(pool->available);
        cwist_free(pool->host);
        cwist_free(pool);
    }
    return NULL;
}

/** Destroy a pool, closing every connection it owns. Safe to call with NULL. */
void cwist_redis_pool_destroy(cwist_redis_pool_t *pool) {
    if (!pool || pool->owner_pid != getpid()) return;
    pthread_mutex_lock(&pool->mtx);
    pool->destroying = true;
    pthread_cond_broadcast(&pool->cond);
    if (pool->timed_waiters > 0 && pool->wake_wr >= 0) {
        const char b = 1;
        for (size_t w = 0; w < pool->timed_waiters; w++) {
            ssize_t n = write(pool->wake_wr, &b, 1);
            (void)n;
        }
    }
    for (size_t i = 0; i < pool->max_conns; i++) {
        if (!pool->available[i] && pool->conns[i]) {
            cwist_redis_t *r = pool->conns[i];
            pthread_mutex_lock(&r->fd_mtx);
            int fd = atomic_load_explicit(&r->fd, memory_order_acquire);
            if (fd >= 0) (void)shutdown(fd, SHUT_RDWR);
            pthread_mutex_unlock(&r->fd_mtx);
        }
    }
    for (;;) {
        bool busy = (pool->timed_waiters > 0 || pool->waiters > 0);
        for (size_t i = 0; i < pool->max_conns && !busy; i++) {
            if (!pool->available[i]) busy = true;
        }
        if (!busy) break;
        pthread_cond_wait(&pool->cond, &pool->mtx);
    }
    /* Unlock pool->mtx before closing connections so pool->mtx -> r->mtx never
     * inverts the r->mtx -> pool->mtx order used by redis_pool_apply_session().
     * All waiters and borrowers have drained and pool->destroying is true. */
    pthread_mutex_unlock(&pool->mtx);
    for (size_t i = 0; i < pool->max_conns; i++) {
        if (pool->conns[i]) cwist_redis_close(pool->conns[i]);
    }
    if (pool->wake_rd >= 0) close(pool->wake_rd);
    if (pool->wake_wr >= 0) close(pool->wake_wr);
    pthread_mutex_destroy(&pool->mtx);
    pthread_cond_destroy(&pool->cond);
    if (pool->auth_password) {
        OPENSSL_cleanse(pool->auth_password, pool->auth_password_len);
        cwist_free(pool->auth_password);
    }
    cwist_free(pool->conns);
    cwist_free(pool->available);
    cwist_free(pool->host);
    cwist_free(pool);
}

cwist_error_t cwist_redis_pool_set_auth(cwist_redis_pool_t *pool, const char *password) {
    if (!pool) return redis_fail(-EINVAL);
    if (pool->owner_pid != getpid()) return redis_fail(-EPERM);
    char *copy = NULL;
    size_t copy_len = 0;
    if (password && password[0] != '\0') {
        const char *allow_insecure = getenv("CWIST_REDIS_ALLOW_INSECURE_AUTH");
        if (!redis_sockaddr_is_loopback(&pool->peer, pool->peer_len) &&
            (!allow_insecure || strcmp(allow_insecure, "1") != 0)) {
            return redis_fail(-EPERM);
        }
        copy_len = strlen(password);
        copy = cwist_strdup(password);
        if (!copy) return redis_fail(-ENOMEM);
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(copy);
    }
    pthread_mutex_lock(&pool->mtx);
    if (pool->auth_password) {
        OPENSSL_cleanse(pool->auth_password, pool->auth_password_len);
        cwist_free(pool->auth_password);
    }
    pool->auth_password = copy;
    pool->auth_password_len = copy_len;
    pool->config_gen++;
    pthread_mutex_unlock(&pool->mtx);
    return redis_code_error(0);
}

cwist_error_t cwist_redis_pool_set_db(cwist_redis_pool_t *pool, int db_index) {
    if (!pool || db_index < 0) return redis_fail(-EINVAL);
    if (pool->owner_pid != getpid()) return redis_fail(-EPERM);
    pthread_mutex_lock(&pool->mtx);
    pool->db_index = db_index;
    pool->has_db_index = true;
    pool->config_gen++;
    pthread_mutex_unlock(&pool->mtx);
    return redis_code_error(0);
}

/** Acquire an idle pool connection, blocking on the condition variable until
 * one becomes available. A slot whose socket was discarded by the timed API
 * is reconnected (to the cached peer, within CWIST_REDIS_CONNECT_TIMEOUT_MS)
 * before it is handed out; if
 * that fails the command fails on the closed handle as before.
 * @return A connection marked in-use; NULL when @p pool is NULL, destroying,
 *         or inherited across fork. */
static cwist_redis_t *redis_pool_acquire(cwist_redis_pool_t *pool) {
    if (!pool || pool->owner_pid != getpid()) return NULL;
    pthread_mutex_lock(&pool->mtx);
    while (!pool->destroying) {
        for (size_t i = 0; i < pool->max_conns; i++) {
            if (pool->available[i]) {
                pool->available[i] = false;
                pthread_mutex_unlock(&pool->mtx);
                cwist_redis_t *r = pool->conns[i];
                pthread_mutex_lock(&r->mtx);
                if (atomic_load_explicit(&r->fd, memory_order_relaxed) >= 0 &&
                    redis_conn_unclean(r))
                    redis_conn_discard(r);
                uint64_t deadline =
                    redis_now_ns() + (uint64_t)CWIST_REDIS_CONNECT_TIMEOUT_MS * 1000000ULL;
                if (atomic_load_explicit(&r->fd, memory_order_relaxed) < 0) {
                    (void)redis_reconnect(pool, r, deadline);
                } else if (redis_pool_apply_session(pool, r, deadline) != 0) {
                    redis_conn_discard(r);
                }
                pthread_mutex_unlock(&r->mtx);
                return r;
            }
        }
        pool->waiters++;
        pthread_cond_wait(&pool->cond, &pool->mtx);
        pool->waiters--;
        if (pool->destroying && pool->waiters == 0) pthread_cond_broadcast(&pool->cond);
    }
    pthread_mutex_unlock(&pool->mtx);
    return NULL;
}

/** Return a connection to the pool and signal a waiting acquirer (one
 * condition waiter plus, when present, the timed waiters' wake pipe). */
static void redis_pool_release(cwist_redis_pool_t *pool, cwist_redis_t *r) {
    if (!pool || !r || pool->owner_pid != getpid()) return;
    pthread_mutex_lock(&pool->mtx);
    for (size_t i = 0; i < pool->max_conns; i++) {
        if (pool->conns[i] == r) {
            pool->available[i] = true;
            if (pool->destroying)
                pthread_cond_broadcast(&pool->cond);
            else
                pthread_cond_signal(&pool->cond);
            if (pool->timed_waiters > 0 && pool->wake_wr >= 0) {
                /* Non-blocking; a full pipe is already readable. */
                const char b = 1;
                ssize_t n = write(pool->wake_wr, &b, 1);
                (void)n;
            }
            break;
        }
    }
    pthread_mutex_unlock(&pool->mtx);
}

/** Pool wrapper of cwist_redis_get(): acquires a connection, runs GET, and
 * releases the connection. See cwist_redis_get() for parameter details. */
cwist_error_t cwist_redis_pool_get(cwist_redis_pool_t *pool, const char *key, char **out_value) {
    cwist_redis_t *r = redis_pool_acquire(pool);
    if (!r) return redis_fail(-EINVAL);
    cwist_error_t err = cwist_redis_get(r, key, out_value);
    redis_pool_release(pool, r);
    return err;
}

/** Pool wrapper of cwist_redis_set(): acquires a connection, runs SET, and
 * releases the connection. See cwist_redis_set() for parameter details. */
cwist_error_t cwist_redis_pool_set(cwist_redis_pool_t *pool, const char *key, const char *value) {
    cwist_redis_t *r = redis_pool_acquire(pool);
    if (!r) return redis_fail(-EINVAL);
    cwist_error_t err = cwist_redis_set(r, key, value);
    redis_pool_release(pool, r);
    return err;
}

/** Pool wrapper of cwist_redis_setex(): acquires a connection, runs SETEX, and
 * releases the connection. See cwist_redis_setex() for parameter details. */
cwist_error_t cwist_redis_pool_setex(cwist_redis_pool_t *pool, const char *key, const char *value,
                                     int seconds) {
    cwist_redis_t *r = redis_pool_acquire(pool);
    if (!r) return redis_fail(-EINVAL);
    cwist_error_t err = cwist_redis_setex(r, key, value, seconds);
    redis_pool_release(pool, r);
    return err;
}

/** Pool wrapper of cwist_redis_del(): acquires a connection, runs DEL, and
 * releases the connection. See cwist_redis_del() for parameter details. */
cwist_error_t cwist_redis_pool_del(cwist_redis_pool_t *pool, const char *key) {
    cwist_redis_t *r = redis_pool_acquire(pool);
    if (!r) return redis_fail(-EINVAL);
    cwist_error_t err = cwist_redis_del(r, key);
    redis_pool_release(pool, r);
    return err;
}

/** Pool wrapper of cwist_redis_publish(): acquires a connection, runs
 * PUBLISH, and releases the connection. See cwist_redis_publish() for
 * parameter details. */
cwist_error_t cwist_redis_pool_publish(cwist_redis_pool_t *pool, const char *channel,
                                       const char *message) {
    cwist_redis_t *r = redis_pool_acquire(pool);
    if (!r) return redis_fail(-EINVAL);
    cwist_error_t err = cwist_redis_publish(r, channel, message);
    redis_pool_release(pool, r);
    return err;
}

/** Pool wrapper of cwist_redis_command_argv(): acquires a connection, runs the
 * argv command, and releases the connection. See cwist_redis_command_argv()
 * for parameter details. */
cwist_error_t cwist_redis_pool_command_argv(cwist_redis_pool_t *pool, size_t argc,
                                            const void *const *argv, const size_t *argv_lens,
                                            char **out, size_t *out_len) {
    cwist_redis_t *r = redis_pool_acquire(pool);
    if (!r) return redis_fail(-EINVAL);
    cwist_error_t err = cwist_redis_command_argv(r, argc, argv, argv_lens, out, out_len);
    redis_pool_release(pool, r);
    return err;
}

/* --- Deadline-bounded pooled command ------------------------------------ */

/** Wait for a release for at most the time left before @p deadline.
 * Caller holds pool->mtx (dropped while sleeping). Wakeups (releases,
 * timeouts, spurious) are all handled by the caller rescanning the slots and
 * re-checking the deadline.
 *
 * Preferred path: poll() the wake pipe. A release that lands between the
 * unlock and poll() leaves a byte in the pipe, so it is never lost. Each
 * wakeup consumes at most one byte so concurrent timed waiters cannot steal
 * each other's notifications; the last waiter out drains leftovers (safe
 * because no waiter can be inside poll() while the count is zero). */
static void redis_pool_wait_until(cwist_redis_pool_t *pool, uint64_t deadline) {
    uint64_t now = redis_now_ns();
    if (now >= deadline) return;
    uint64_t rem = deadline - now;
    if (pool->wake_rd >= 0) {
        uint64_t ms = (rem + 999999u) / 1000000u;
        struct pollfd pfd = {.fd = pool->wake_rd, .events = POLLIN, .revents = 0};
        pool->timed_waiters++;
        pthread_mutex_unlock(&pool->mtx);
        (void)poll(&pfd, 1, ms > (uint64_t)INT_MAX ? INT_MAX : (int)ms);
        pthread_mutex_lock(&pool->mtx);
        pool->timed_waiters--;
        char sink[64];
        if (pool->timed_waiters == 0) {
            while (read(pool->wake_rd, sink, sizeof(sink)) > 0) {
            }
            if (pool->destroying) pthread_cond_broadcast(&pool->cond);
        } else {
            ssize_t n = read(pool->wake_rd, sink, 1);
            (void)n;
        }
        return;
    }
    /* Pipe allocation failed: use short monotonic rechecks, not a
     * realtime condition timer that can jump backwards or be coalesced. */
    int ms = redis_remaining_ms(deadline);
    pool->waiters++;
    pthread_mutex_unlock(&pool->mtx);
    if (ms > 0) (void)poll(NULL, 0, ms < 2 ? ms : 2);
    pthread_mutex_lock(&pool->mtx);
    pool->waiters--;
    if (pool->waiters == 0 && pool->destroying) pthread_cond_broadcast(&pool->cond);
}

/** Claim a free slot before @p deadline, preferring one whose socket is
 * still open. Slots are rescanned after every wakeup before the deadline is
 * checked, so a release signal consumed here is never lost: either this
 * caller takes the slot (and later releases it, signalling again) or no
 * slot was free.
 * @return 0 with *@p out set, -ECANCELED if destroying, or -ETIMEDOUT. */
static int redis_pool_acquire_deadline(cwist_redis_pool_t *pool, uint64_t deadline,
                                       cwist_redis_t **out) {
    pthread_mutex_lock(&pool->mtx);
    for (;;) {
        if (pool->destroying) {
            pthread_mutex_unlock(&pool->mtx);
            return -ECANCELED;
        }
        size_t pick = pool->max_conns;
        for (size_t i = 0; i < pool->max_conns; i++) {
            if (!pool->available[i]) continue;
            if (pick == pool->max_conns) pick = i;
            if (atomic_load_explicit(&pool->conns[i]->fd, memory_order_acquire) >= 0) {
                pick = i;
                break;
            }
        }
        if (pick < pool->max_conns) {
            pool->available[pick] = false;
            pthread_mutex_unlock(&pool->mtx);
            *out = pool->conns[pick];
            return 0;
        }
        if (redis_now_ns() >= deadline) {
            pthread_mutex_unlock(&pool->mtx);
            return -ETIMEDOUT;
        }
        redis_pool_wait_until(pool, deadline);
    }
}

/** Number of decimal digits in @p v. */
static size_t redis_digits(size_t v) {
    size_t n = 1;
    while (v >= 10) {
        v /= 10;
        n++;
    }
    return n;
}

/** Validate argv and compute the exact RESP frame size without touching any
 * argument bytes. @return 0 or -EINVAL (bad pointer/length, size limits). */
static int redis_frame_size(size_t argc, const void *const *argv, const size_t *argv_lens,
                            size_t *out) {
    if (argc > CWIST_REDIS_TIMED_MAX_ARGC) return -EINVAL;
    size_t total = 1 + redis_digits(argc) + 2;
    for (size_t i = 0; i < argc; i++) {
        size_t len = argv_lens[i];
        if (!argv[i] && len) return -EINVAL;
        if (len > CWIST_REDIS_TIMED_MAX_FRAME) return -EINVAL;
        size_t part = 1 + redis_digits(len) + 2 + len + 2;
        if (part > CWIST_REDIS_TIMED_MAX_FRAME - total) return -EINVAL;
        total += part;
    }
    *out = total;
    return 0;
}

typedef struct redis_timed_parse {
    cwist_redis_t *r;
    uint64_t deadline;
    size_t nodes;
    size_t payload;
} redis_timed_parse;

/** Copy @p len bytes into a new NUL-terminated cwist_alloc() string. */
static char *redis_copy_str(const char *src, size_t len) {
    char *s = cwist_alloc(len + 1);
    if (!s) return NULL;
    if (len) memcpy(s, src, len);
    s[len] = '\0';
    return s;
}

/** Strict, limit-checked, deadline-bounded RESP2 parser.
 * @return 0 with *@p out set, or a negative errno with *@p out NULL. Any
 *         failure leaves the stream position undefined (caller discards). */
static int redis_timed_read(redis_timed_parse *ps, int depth, cwist_redis_reply_t **out) {
    *out = NULL;
    if (ps->nodes > CWIST_REDIS_TIMED_MAX_NODES) return -EPROTO;
    cwist_redis_t *r = ps->r;
    size_t n = 0;
    int rc = redis_peek_line(r, ps->deadline, &n);
    if (rc != 0) return rc;
    if (n == 0) return -EPROTO;
    const char *line = r->recv_buf;
    char type = line[0];
    long long v = 0;
    if ((type == ':' || type == '$' || type == '*') && !redis_parse_ll(line + 1, n - 1, &v))
        return -EPROTO;
    if (type != '+' && type != '-' && type != ':' && type != '$' && type != '*') return -EPROTO;
    if (n - 1 > CWIST_REDIS_TIMED_MAX_PAYLOAD - ps->payload) return -EPROTO;

    cwist_redis_reply_t *node = cwist_alloc(sizeof(*node));
    if (!node) return -ENOMEM;
    node->type = type;
    rc = -EPROTO;
    switch (type) {
        case '+':
        case '-':
        case ':':
            ps->payload += n - 1;
            node->str = redis_copy_str(line + 1, n - 1);
            if (!node->str) {
                rc = -ENOMEM;
                goto fail;
            }
            node->len = n - 1;
            node->integer = type == ':' ? v : 0;
            redis_consume(r, n + 2);
            break;
        case '$': {
            redis_consume(r, n + 2);
            if (v == -1) {
                node->integer = -1;
                break;
            }
            if (v < 0 || (unsigned long long)v > CWIST_REDIS_TIMED_MAX_BULK ||
                (size_t)v > CWIST_REDIS_TIMED_MAX_PAYLOAD - ps->payload)
                goto fail;
            ps->payload += (size_t)v;
            node->str = cwist_alloc((size_t)v + 1);
            if (!node->str) {
                rc = -ENOMEM;
                goto fail;
            }
            rc = redis_read_exact(r, node->str, (size_t)v, ps->deadline);
            if (rc != 0) goto fail;
            node->str[v] = '\0';
            node->len = (size_t)v;
            node->integer = v;
            char crlf[2];
            rc = redis_read_exact(r, crlf, 2, ps->deadline);
            if (rc != 0) goto fail;
            if (crlf[0] != '\r' || crlf[1] != '\n') {
                rc = -EPROTO;
                goto fail;
            }
            break;
        }
        case '*':
            redis_consume(r, n + 2);
            if (v == -1) {
                node->integer = -1;
                break;
            }
            if (v < 0 || depth >= CWIST_REDIS_TIMED_MAX_DEPTH ||
                (unsigned long long)v > CWIST_REDIS_TIMED_MAX_NODES - ps->nodes)
                goto fail;
            node->integer = v;
            node->elements = 0;
            if (v > 0) {
                /* Reserve declared child slots up front and grow the pointer
                 * array lazily to prevent nested-array amplification DoS. */
                ps->nodes += (size_t)v;
                size_t target = (size_t)v;
                size_t cap = target < 64 ? target : 64;
                node->element = cwist_alloc_array(cap, sizeof(*node->element));
                if (!node->element) {
                    rc = -ENOMEM;
                    goto fail;
                }
                for (size_t i = 0; i < target; i++) {
                    if (i == cap) {
                        size_t next_cap = (cap > target / 2) ? target : cap * 2;
                        cwist_redis_reply_t **grown =
                            cwist_realloc(node->element, next_cap * sizeof(*node->element));
                        if (!grown) {
                            rc = -ENOMEM;
                            goto fail;
                        }
                        node->element = grown;
                        cap = next_cap;
                    }
                    node->element[i] = NULL;
                    node->elements = i + 1;
                    rc = redis_timed_read(ps, depth + 1, &node->element[i]);
                    if (rc != 0) goto fail;
                }
            }
            break;
    }
    *out = node;
    return 0;
fail:
    cwist_redis_reply_free(node);
    return rc;
}

/** Execute one RESP2 command frame on @p r under @p deadline (caller holds r->mtx).
 * Leaves r->fd in blocking mode. Returns 0 on non-error reply, negative errno otherwise. */
static int redis_session_cmd_deadline(cwist_redis_t *r, size_t argc, const void *const *argv,
                                      const size_t *argv_lens, uint64_t deadline, bool cleanse) {
    size_t frame_len = 0;
    int rc = redis_frame_size(argc, argv, argv_lens, &frame_len);
    if (rc != 0) return rc;
    char *frame = cwist_alloc(frame_len + 1);
    if (!frame) return -ENOMEM;
    rc = redis_frame_fill(frame, frame_len + 1, argc, argv, argv_lens);
    if (rc != 0) {
        if (cleanse) OPENSSL_cleanse(frame, frame_len);
        cwist_free(frame);
        return rc;
    }

#if !defined(MSG_NOSIGNAL) && defined(SO_NOSIGPIPE)
    int nosig = 1;
    (void)setsockopt(r->fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif
    int fl = fcntl(r->fd, F_GETFL, 0);
    if (fl < 0 || fcntl(r->fd, F_SETFL, fl | O_NONBLOCK) != 0) {
        rc = -EIO;
    } else {
        rc = redis_send_deadline(r->fd, frame, frame_len, deadline);
        cwist_redis_reply_t *tree = NULL;
        if (rc == 0) {
            redis_timed_parse ps = {.r = r, .deadline = deadline, .nodes = 1, .payload = 0};
            rc = redis_timed_read(&ps, 0, &tree);
        }
        if (rc == 0 && fcntl(r->fd, F_SETFL, fl) != 0) rc = -EIO;
        if (rc == 0 && (r->recv_len != 0 || !tree || tree->type == '-')) rc = -EPROTO;
        cwist_redis_reply_free(tree);
    }
    if (cleanse) OPENSSL_cleanse(frame, frame_len);
    cwist_free(frame);
    return rc;
}

/** Replay configured pool AUTH and SELECT onto @p r if its applied_gen lags pool->config_gen.
 * Caller holds r->mtx (and must NOT hold pool->mtx). */
static int redis_pool_apply_session(cwist_redis_pool_t *pool, cwist_redis_t *r, uint64_t deadline) {
    pthread_mutex_lock(&pool->mtx);
    uint64_t target_gen = pool->config_gen;
    if (r->applied_gen == target_gen) {
        pthread_mutex_unlock(&pool->mtx);
        return 0;
    }
    bool has_db = pool->has_db_index;
    int db_index = pool->db_index;
    char *pw = NULL;
    size_t pw_len = 0;
    if (pool->auth_password && pool->auth_password_len > 0) {
        pw_len = pool->auth_password_len;
        pw = cwist_alloc(pw_len + 1);
        if (!pw) {
            pthread_mutex_unlock(&pool->mtx);
            return -ENOMEM;
        }
        memcpy(pw, pool->auth_password, pw_len + 1);
    }
    pthread_mutex_unlock(&pool->mtx);

    int rc = 0;
    if (pw) {
        const char *allow_insecure = getenv("CWIST_REDIS_ALLOW_INSECURE_AUTH");
        if (!redis_peer_is_loopback(r) && (!allow_insecure || strcmp(allow_insecure, "1") != 0)) {
            rc = -EPERM;
        } else {
            const void *auth_argv[2] = {"AUTH", pw};
            size_t auth_lens[2] = {4, pw_len};
            rc = redis_session_cmd_deadline(r, 2, auth_argv, auth_lens, deadline, true);
        }
        OPENSSL_cleanse(pw, pw_len);
        cwist_free(pw);
        if (rc != 0) return rc;
    }
    if (has_db) {
        char db_buf[16];
        snprintf(db_buf, sizeof(db_buf), "%d", db_index);
        const void *sel_argv[2] = {"SELECT", db_buf};
        size_t sel_lens[2] = {6, strlen(db_buf)};
        rc = redis_session_cmd_deadline(r, 2, sel_argv, sel_lens, deadline, false);
        if (rc != 0) return rc;
    }
    r->applied_gen = target_gen;
    return 0;
}

/** Deadline-bounded pooled command; see cwist_redis.h for the contract. */
cwist_error_t cwist_redis_pool_command_argv_reply_timeout(cwist_redis_pool_t *pool, size_t argc,
                                                          const void *const *argv,
                                                          const size_t *argv_lens,
                                                          unsigned timeout_ms,
                                                          cwist_redis_reply_t **reply) {
    if (reply) *reply = NULL;
    if (!pool || !argc || !argv || !argv_lens || !reply || timeout_ms == 0)
        return redis_code_error(-EINVAL);
    const uint64_t deadline = redis_now_ns() + (uint64_t)timeout_ms * 1000000u;
    /* A fork() child shares the parent's sockets and may hold a copy of a
     * locked mutex: reject before touching any pool state. */
    if (pool->owner_pid != getpid()) return redis_code_error(-EPERM);

    size_t frame_len = 0;
    int rc = redis_frame_size(argc, argv, argv_lens, &frame_len);
    if (rc != 0) return redis_code_error(rc);
    char *frame = cwist_malloc(frame_len + 1);
    if (!frame) return redis_code_error(-ENOMEM);
    rc = redis_frame_fill(frame, frame_len + 1, argc, argv, argv_lens);
    if (rc != 0) {
        cwist_free(frame);
        return redis_code_error(rc);
    }

    cwist_redis_t *r = NULL;
    rc = redis_pool_acquire_deadline(pool, deadline, &r);
    if (rc != 0) {
        cwist_free(frame);
        return redis_code_error(rc);
    }

    cwist_redis_reply_t *tree = NULL;
    pthread_mutex_lock(&r->mtx);
    if (redis_now_ns() >= deadline) {
        rc = -ETIMEDOUT;
    } else {
        /* Nothing has been sent yet, so replacing a stale, hung-up, or
         * previously discarded connection is not a retry. */
        if (r->fd >= 0 && redis_conn_unclean(r)) redis_conn_discard(r);
        if (r->fd < 0) {
            rc = redis_reconnect(pool, r, deadline);
        } else {
            rc = redis_pool_apply_session(pool, r, deadline);
            if (rc != 0) redis_conn_discard(r);
        }
    }
    if (rc == 0) {
#if !defined(MSG_NOSIGNAL) && defined(SO_NOSIGPIPE)
        /* No per-send flag: mark the (possibly legacy-created) socket. */
        int nosig = 1;
        (void)setsockopt(r->fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif
        /* Non-blocking only for this call; legacy APIs expect blocking fds. */
        int fl = fcntl(r->fd, F_GETFL, 0);
        if (fl < 0 || fcntl(r->fd, F_SETFL, fl | O_NONBLOCK) != 0) rc = -EIO;
        /* From the first written byte on, the command is ambiguous: any
         * failure discards the connection and is never retried. */
        if (rc == 0) rc = redis_send_deadline(r->fd, frame, frame_len, deadline);
        if (rc == 0) {
            redis_timed_parse ps = {.r = r, .deadline = deadline, .nodes = 1, .payload = 0};
            rc = redis_timed_read(&ps, 0, &tree);
        }
        if (rc == 0 && fcntl(r->fd, F_SETFL, fl) != 0) rc = -EIO;
        /* Bytes beyond the reply mean the peer is out of sync with us. */
        if (rc != 0 || r->recv_len != 0) redis_conn_discard(r);
        if (rc == 0 && tree->type == '-') {
            cwist_redis_reply_free(tree);
            tree = NULL;
            rc = -EBADMSG;
        }
    }
    pthread_mutex_unlock(&r->mtx);
    redis_pool_release(pool, r);
    cwist_free(frame);
    if (rc != 0) {
        cwist_redis_reply_free(tree);
        return redis_code_error(rc);
    }
    *reply = tree;
    return redis_code_error(0);
}
