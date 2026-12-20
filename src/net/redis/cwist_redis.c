/**
 * @file cwist_redis.c
 * @brief Minimal RESP2 Redis client with connection pooling.
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/net/redis/cwist_redis.h>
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
#include <netdb.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <pthread.h>

/* A server that closed the connection is an error to report, not a signal. */
#ifdef MSG_NOSIGNAL
#define CWIST_REDIS_NOSIGNAL MSG_NOSIGNAL
#else
#define CWIST_REDIS_NOSIGNAL 0
#endif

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

struct cwist_redis {
    _Atomic int fd;
    char *host;
    int port;
    char recv_buf[CWIST_REDIS_BUF_SIZE];
    size_t recv_len;
    atomic_int closing;
    pthread_mutex_t mtx;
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
};

struct cwist_redis_pool {
    char *host;
    int port;
    size_t max_conns;
    cwist_redis_t **conns;
    bool *available;
    pthread_mutex_t mtx;
    pthread_cond_t cond;
    size_t waiters;
    bool destroying;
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

/** Connect a new blocking socket to one resolved address within
 * CWIST_REDIS_CONNECT_TIMEOUT_MS, with the blocking-API I/O timeouts set.
 * @return Connected socket fd, or -1. */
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
    struct timeval timeout = {
        .tv_sec = CWIST_REDIS_IO_TIMEOUT_MS / 1000,
        .tv_usec = (CWIST_REDIS_IO_TIMEOUT_MS % 1000) * 1000,
    };
    if (rc != 0 || fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) != 0 ||
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0) {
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

// codeql[cpp/cleartext-transmission]
/** Send a buffer fully over the socket, retrying on EINTR.
 * @return 0 if all bytes were sent, -1 on send error or disconnect. */
static int redis_send_all(int fd, const char *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        /* RESP speaks plaintext TCP by design (same as redis-cli without
         * --tls). Credentials must be protected at the deployment layer:
         * loopback/Unix sockets, private network, or a TLS-terminating proxy
         * such as stunnel/spiped in front of Redis. */
        ssize_t n = send(fd, buf + sent, len - sent, CWIST_REDIS_NOSIGNAL); // codeql[cpp/cleartext-transmission]
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

/** Read one CRLF-terminated RESP line from the connection's buffered stream,
 * stripping the trailing "\r\n".
 * @param line Output buffer of @p line_len bytes.
 * @return 0 on success, -1 on I/O error, disconnect, or line longer than
 *         @p line_len - 1 bytes. Not thread-safe by itself; callers must hold
 *         the connection mutex. */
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
                    if (pos < r->recv_len)
                        memmove(r->recv_buf, r->recv_buf + pos, r->recv_len - pos);
                    r->recv_len -= pos;
                    return -1;
                }
                if (c == '\n') {
                    if (i == 0 || line[i - 1] != '\r') {
                        if (pos < r->recv_len)
                            memmove(r->recv_buf, r->recv_buf + pos, r->recv_len - pos);
                        r->recv_len -= pos;
                        return -1;
                    }
                    line[--i] = '\0';
                    if (out_len) *out_len = i;
                    if (pos < r->recv_len)
                        memmove(r->recv_buf, r->recv_buf + pos, r->recv_len - pos);
                    r->recv_len -= pos;
                    return 0;
                }
                if (i > 0 && line[i - 1] == '\r') {
                    if (pos < r->recv_len)
                        memmove(r->recv_buf, r->recv_buf + pos, r->recv_len - pos);
                    r->recv_len -= pos;
                    return -1;
                }
                line[i++] = c;
            }
            if (pos < r->recv_len)
                memmove(r->recv_buf, r->recv_buf + pos, r->recv_len - pos);
            r->recv_len -= pos;
            if (i >= line_len - 1) return -1;
        }
        int fd = atomic_load_explicit(&r->fd, memory_order_relaxed);
        if (fd < 0) return -1;
        ssize_t n =
            recv(fd, r->recv_buf + r->recv_len, CWIST_REDIS_BUF_SIZE - r->recv_len - 1, 0);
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
        int fd = atomic_load_explicit(&r->fd, memory_order_relaxed);
        if (fd < 0) return -1;
        ssize_t n =
            recv(fd, r->recv_buf + r->recv_len, CWIST_REDIS_BUF_SIZE - r->recv_len - 1, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        r->recv_len += (size_t)n;
    }
    return 0;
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

/** Flatten a reply tree into the legacy out_value/out_len contract. */
static void flatten_reply(const cwist_redis_reply_t *tree, char **out_value, size_t *out_len) {
    if (out_value) *out_value = NULL;
    if (out_len) *out_len = 0;
    if (!tree) return;
    if (out_value) {
        if ((tree->type == '+' || tree->type == ':') && tree->str) {
            *out_value = cwist_strdup(tree->str);
            if (out_len) *out_len = strlen(tree->str);
        } else if (tree->type == '$' && tree->str) {
            char *buf = cwist_alloc(tree->len + 1);
            if (!buf) return; /* legacy contract: allocation failure yields NULL */
            memcpy(buf, tree->str, tree->len);
            buf[tree->len] = '\0';
            *out_value = buf;
            if (out_len) *out_len = tree->len;
        }
    } else if (out_len && tree->str) {
        *out_len = tree->len;
    }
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
    if (++budget->nodes > CWIST_REDIS_MAX_REPLY_NODES) {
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
            node->elements = count > 0 ? (size_t)count : 0;
            if (count > 0) {
                node->element = cwist_alloc_array((size_t)count, sizeof(*node->element));
                if (!node->element) goto fail;
                for (long long i = 0; i < count; i++) {
                    node->element[i] = NULL;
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
    redis_resp_budget_t budget = {0, 0};
    return redis_read_resp_budget(r, depth, &budget, out);
}

/** Compatibility wrapper: flatten a reply tree into the legacy
 * out_value/out_len contract (arrays and errors yield NULL, like before). */
static cwist_error_t read_reply(cwist_redis_t *r, char **out_value, size_t *out_len,
                                char *out_type) {
    cwist_redis_reply_t *tree = NULL;
    cwist_error_t err = redis_read_resp(r, 0, &tree);
    if (out_type) *out_type = tree ? (char)tree->type : '\0';
    if (err.error.err_i16 != 0 || !tree) {
        cwist_redis_reply_free(tree);
        return err;
    }
    char *value = NULL;
    size_t len = 0;
    flatten_reply(tree, &value, &len);
    if (out_value) {
        *out_value = value;
        if (out_len) *out_len = len;
    } else {
        cwist_free(value);
        if (out_len) *out_len = len;
    }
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

/** Close a pooled connection's socket and drop buffered bytes after a
 * transport/parse error or leftover pipelined data. */
static void redis_conn_discard(cwist_redis_t *r) {
    int fd = atomic_load_explicit(&r->fd, memory_order_relaxed);
    if (fd >= 0) {
        close(fd);
        atomic_store_explicit(&r->fd, -1, memory_order_release);
    }
    r->recv_len = 0;
    r->poisoned = false;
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
    int fd = atomic_load_explicit(&r->fd, memory_order_relaxed);
    if (fd < 0 || r->poisoned) {
        err = redis_fail(-EIO);
    } else {
        err = redis_send_all(fd, frame, frame_len) == 0 ? redis_read_resp(r, 0, out_tree)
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
    flatten_reply(tree, &value, &len);
    if (out_value) {
        *out_value = value;
        if (out_len) *out_len = len;
    } else {
        cwist_free(value);
        if (out_len) *out_len = len;
    }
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

cwist_error_t cwist_redis_command_argv_reply(cwist_redis_t *r, size_t argc, const void *const *argv,
                                             const size_t *argv_lens, cwist_redis_reply_t **reply) {
    if (!r || !argc || !argv || !argv_lens || !reply) return redis_fail(-EINVAL);
    *reply = NULL;
    cwist_sstring *frame = cwist_sstring_create();
    if (!frame) return redis_fail(-ENOMEM);
    char count[32];
    snprintf(count, sizeof(count), "*%zu\r\n", argc);
    if (cwist_sstring_append_len(frame, count, strlen(count)).error.err_i8) goto fail;
    for (size_t i = 0; i < argc; ++i) {
        if (!argv[i] && argv_lens[i]) goto fail;
        char len[32];
        snprintf(len, sizeof(len), "$%zu\r\n", argv_lens[i]);
        if (cwist_sstring_append_len(frame, len, strlen(len)).error.err_i8 ||
            (argv_lens[i] && cwist_sstring_append_len(frame, argv[i], argv_lens[i]).error.err_i8) ||
            cwist_sstring_append_len(frame, "\r\n", 2).error.err_i8)
            goto fail;
    }
    cwist_error_t err = redis_command_frame_tree(r, frame->data, frame->size, reply);
    cwist_sstring_destroy(frame);
    /* Unlike the legacy string API, surface Redis '-' error replies as
     * failure so callers can tell a server error from an empty array. */
    if (cwist_error_is_ok(&err) && *reply && (*reply)->type == '-') {
        cwist_redis_reply_free(*reply);
        *reply = NULL;
        return redis_fail(-EPROTO);
    }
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
    pthread_mutex_init(&r->mtx, NULL);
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
    int fd = atomic_load_explicit(&r->fd, memory_order_relaxed);
    if (fd >= 0) {
        close(fd);
        atomic_store_explicit(&r->fd, -1, memory_order_release);
    }
    pthread_mutex_unlock(&r->mtx);
    cwist_free(r->host);
    pthread_mutex_destroy(&r->mtx);
    cwist_free(r);
}

void cwist_redis_close(cwist_redis_t *r) {
    if (!r || atomic_exchange(&r->closing, 1)) return;
    int fd = atomic_load_explicit(&r->fd, memory_order_acquire);
    if (fd >= 0) (void)shutdown(fd, SHUT_RDWR);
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
static bool redis_peer_is_loopback(const cwist_redis_t *r) {
    struct sockaddr_storage peer;
    socklen_t peer_len = sizeof(peer);
    int fd = atomic_load_explicit(&r->fd, memory_order_acquire);
    if (fd < 0 || getpeername(fd, (struct sockaddr *)&peer, &peer_len) != 0) return false;
    if (peer.ss_family == AF_INET)
        return ntohl(((const struct sockaddr_in *)&peer)->sin_addr.s_addr) == INADDR_LOOPBACK;
    if (peer.ss_family == AF_INET6)
        return IN6_IS_ADDR_LOOPBACK(&((const struct sockaddr_in6 *)&peer)->sin6_addr);
    return false;
}

cwist_error_t cwist_redis_auth(cwist_redis_t *r, const char *username, const char *password) {
    if (!r || !password) return redis_fail(-EINVAL);
    const char *allow_insecure = getenv("CWIST_REDIS_ALLOW_INSECURE_AUTH");
    if (!redis_peer_is_loopback(r) && (!allow_insecure || strcmp(allow_insecure, "1") != 0)) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -EPERM;
        return err;
    }
    cwist_redis_reply_t *reply = NULL;
    cwist_error_t err;
    if (username) {
        const void *args[3] = {"AUTH", username, password};
        size_t lengths[3] = {4, strlen(username), strlen(password)};
        err = cwist_redis_command_argv_reply(r, 3, args, lengths, &reply);
    } else {
        const void *args[2] = {"AUTH", password};
        size_t lengths[2] = {4, strlen(password)};
        err = cwist_redis_command_argv_reply(r, 2, args, lengths, &reply);
    }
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
    if (atomic_load(&r->closing) || atomic_load_explicit(&r->fd, memory_order_relaxed) < 0 ||
        r->poisoned) {
        pthread_mutex_unlock(&r->mtx);
        cwist_sstring_destroy(cmd);
        return redis_fail(-EIO);
    }
    r->sub_thread = pthread_self();
    atomic_store(&r->sub_active, 1);

    bool sub_failed = false;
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
        err = read_reply(r, &out, NULL, NULL);
        cwist_free(out);
        if (err.error.err_i16 != 0) {
            sub_failed = true;
            goto done;
        }
    }

    /* Blocking read loop for messages. The loop keeps holding the connection
     * mutex: cwist_redis_close() from another thread shuts the socket down,
     * then waits for this mutex before it frees the handle. Nothing touches
     * @p r after the unlock. */
    err = (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = 0};
    /* A closed handle delivers nothing more, buffered messages included. */
    while (!atomic_load(&r->closing)) {
        char line[CWIST_REDIS_LINE_MAX];
        size_t line_len = 0;
        if (redis_recv_line(r, line, sizeof(line), &line_len) != 0) {
            sub_failed = true;
            break;
        }
        if (line_len == 0 || line[0] != '*') {
            err = redis_fail(-EPROTO);
            sub_failed = true;
            break;
        }
        long long arr_count = 0;
        if (!redis_parse_ll(line + 1, line_len - 1, &arr_count) || arr_count < 3 ||
            arr_count > CWIST_REDIS_MAX_REPLY_ELEMENTS) {
            err = redis_fail(-EPROTO);
            sub_failed = true;
            break;
        }

        char *type = NULL;
        char *channel = NULL;
        char *message = NULL;
        bool read_failed = false;
        for (long long i = 0; i < arr_count; i++) {
            char *item = NULL;
            if (read_reply(r, &item, NULL, NULL).error.err_i16 != 0) {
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
            sub_failed = true;
            break;
        }

        if (type && channel && message && strcmp(type, "message") == 0) cb(channel, message, ctx);
        cwist_free(type);
        cwist_free(channel);
        cwist_free(message);
    }

done:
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
    pool->waiters = 0;
    pool->destroying = false;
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

    pthread_mutex_init(&pool->mtx, NULL);
    pthread_cond_init(&pool->cond, NULL);
    return pool;

fail:
    if (pool) {
        for (size_t i = 0; i < max_conns && pool->conns; i++) {
            if (pool->conns[i]) cwist_redis_close(pool->conns[i]);
        }
        cwist_free(pool->conns);
        cwist_free(pool->available);
        cwist_free(pool->host);
        cwist_free(pool);
    }
    return NULL;
}

/** Destroy a pool, closing every connection it owns. Safe to call with NULL. */
void cwist_redis_pool_destroy(cwist_redis_pool_t *pool) {
    if (!pool) return;
    pthread_mutex_lock(&pool->mtx);
    pool->destroying = true;
    pthread_cond_broadcast(&pool->cond);
    for (size_t i = 0; i < pool->max_conns; i++) {
        if (!pool->available[i] && pool->conns[i]) {
            int fd = atomic_load_explicit(&pool->conns[i]->fd, memory_order_acquire);
            if (fd >= 0) (void)shutdown(fd, SHUT_RDWR);
        }
    }
    for (;;) {
        bool busy = (pool->waiters > 0);
        for (size_t i = 0; i < pool->max_conns && !busy; i++) {
            if (!pool->available[i]) busy = true;
        }
        if (!busy) break;
        pthread_cond_wait(&pool->cond, &pool->mtx);
    }
    for (size_t i = 0; i < pool->max_conns; i++) {
        if (pool->conns[i]) cwist_redis_close(pool->conns[i]);
    }
    pthread_mutex_unlock(&pool->mtx);
    pthread_mutex_destroy(&pool->mtx);
    pthread_cond_destroy(&pool->cond);
    cwist_free(pool->conns);
    cwist_free(pool->available);
    cwist_free(pool->host);
    cwist_free(pool);
}

/** Acquire an idle pool connection, blocking on the condition variable until
 * one becomes available. Reconnects a previously discarded socket before
 * returning it.
 * @return A connection marked in-use; NULL when @p pool is NULL or destroying. */
static cwist_redis_t *redis_pool_acquire(cwist_redis_pool_t *pool) {
    if (!pool) return NULL;
    pthread_mutex_lock(&pool->mtx);
    while (!pool->destroying) {
        for (size_t i = 0; i < pool->max_conns; i++) {
            if (pool->available[i]) {
                pool->available[i] = false;
                pthread_mutex_unlock(&pool->mtx);
                cwist_redis_t *r = pool->conns[i];
                pthread_mutex_lock(&r->mtx);
                if (atomic_load_explicit(&r->fd, memory_order_relaxed) < 0) {
                    int fd = redis_open_socket(r->host, r->port);
                    if (fd >= 0) {
                        atomic_store_explicit(&r->fd, fd, memory_order_release);
                        r->recv_len = 0;
                        r->poisoned = false;
                    }
                }
                pthread_mutex_unlock(&r->mtx);
                return r;
            }
        }
        pool->waiters++;
        pthread_cond_wait(&pool->cond, &pool->mtx);
        pool->waiters--;
        if (pool->waiters == 0 && pool->destroying) pthread_cond_broadcast(&pool->cond);
    }
    pthread_mutex_unlock(&pool->mtx);
    return NULL;
}

/** Return a connection to the pool and signal a waiting acquirer. */
static void redis_pool_release(cwist_redis_pool_t *pool, cwist_redis_t *r) {
    if (!pool || !r) return;
    pthread_mutex_lock(&pool->mtx);
    for (size_t i = 0; i < pool->max_conns; i++) {
        if (pool->conns[i] == r) {
            pool->available[i] = true;
            if (pool->destroying)
                pthread_cond_broadcast(&pool->cond);
            else
                pthread_cond_signal(&pool->cond);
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
