#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <cwist/net/db_sync/db_sync.h>
#include <cwist/security/db_crypt/db_crypt.h>
#include <cwist/core/mem/alloc.h>

#include <sqlite3.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <inttypes.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/**
 * @file db_sync.c
 * @brief Minimal TCP protocol for shipping encrypted SQLite snapshots between peers.
 */

static const unsigned char SYNC_MAGIC[4] = {0x43, 0x57, 0x53, 0x59}; /* "CWSY" */
#define DB_SYNC_NONCE_LEN 32
#define DB_SYNC_MAC_LEN 32
#define DB_SYNC_KEY_LEN 32

#define DB_SYNC_KEY_CLIENT 0
#define DB_SYNC_KEY_SERVER 1
#define DB_SYNC_KEY_BLOB 2

#ifndef CWIST_DB_SYNC_MAX_BLOB_SIZE
#define CWIST_DB_SYNC_MAX_BLOB_SIZE ((uint64_t)512 * 1024 * 1024)
#endif
#ifndef CWIST_DB_SYNC_HELLO_TIMEOUT_MS
/* Time one accepted client gets to finish the challenge-response handshake. */
#define CWIST_DB_SYNC_HELLO_TIMEOUT_MS 5000
#endif
#ifndef CWIST_DB_SYNC_MAX_PENDING
#define CWIST_DB_SYNC_MAX_PENDING 64
#endif
#ifndef CWIST_DB_SYNC_MAX_PER_IP
#define CWIST_DB_SYNC_MAX_PER_IP 4
#endif

#ifndef CWIST_DB_SYNC_TIMEOUT_SEC
#define CWIST_DB_SYNC_TIMEOUT_SEC 30
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

typedef struct {
    unsigned char keys[3][DB_SYNC_KEY_LEN];
} db_sync_keys_t;

static int db_sync_derive_keys(const cwist_db_crypt_ctx_t *ctx, db_sync_keys_t *out) {
    static const unsigned char info[] = "CWIST db_sync v2";
    unsigned char salt[DB_SYNC_KEY_LEN] = {0};
    unsigned char prk[DB_SYNC_KEY_LEN];
    unsigned char input[DB_SYNC_KEY_LEN + sizeof(info)];
    unsigned int len = 0;
    if (!HMAC(EVP_sha256(), salt, sizeof(salt), ctx->kek, sizeof(ctx->kek), prk, &len) ||
        len != DB_SYNC_KEY_LEN) {
        return -1;
    }

    int ok = 1;
    for (unsigned int i = 0; i < 3; i++) {
        size_t prefix = (i > 0) ? DB_SYNC_KEY_LEN : 0;
        if (prefix) memcpy(input, out->keys[i - 1], prefix);
        memcpy(input + prefix, info, sizeof(info) - 1);
        input[prefix + sizeof(info) - 1] = (unsigned char)(i + 1);
        len = 0;
        if (!HMAC(EVP_sha256(), prk, sizeof(prk), input, prefix + sizeof(info), out->keys[i],
                  &len) ||
            len != DB_SYNC_KEY_LEN) {
            ok = 0;
            break;
        }
    }
    OPENSSL_cleanse(prk, sizeof(prk));
    OPENSSL_cleanse(input, sizeof(input));
    if (!ok) {
        OPENSSL_cleanse(out, sizeof(*out));
        return -1;
    }
    return 0;
}

static int db_sync_set_nonblock(int fd, bool nonblock) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    int next = nonblock ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    if (next == flags) return 0;
    return fcntl(fd, F_SETFL, next);
}

static int db_sync_configure_socket(int fd) {
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    struct timeval timeout = {.tv_sec = CWIST_DB_SYNC_TIMEOUT_SEC, .tv_usec = 0};
    return setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0 &&
                   setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0
               ? 0
               : -1;
}

static uint64_t db_sync_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static int db_sync_connect(const struct addrinfo *addresses, uint64_t deadline) {
    for (const struct addrinfo *ai = addresses; ai; ai = ai->ai_next) {
        if (db_sync_now_ms() >= deadline) break;
        int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
            close(fd);
            continue;
        }
        int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc != 0 && (errno == EINPROGRESS || errno == EINTR)) {
            struct pollfd pfd = {.fd = fd, .events = POLLOUT};
            do {
                uint64_t now = db_sync_now_ms();
                if (now >= deadline) {
                    rc = 0;
                    break;
                }
                uint64_t rem = deadline - now;
                int timeout_ms = rem > (uint64_t)INT_MAX ? INT_MAX : (int)rem;
                rc = poll(&pfd, 1, timeout_ms);
            } while (rc < 0 && errno == EINTR);
            if (rc > 0) {
                int error = 0;
                socklen_t len = sizeof(error);
                rc = getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) == 0 && error == 0 ? 0 : -1;
            } else {
                rc = -1;
            }
        }
        if (rc != 0 || fcntl(fd, F_SETFL, flags) != 0 || db_sync_configure_socket(fd) != 0) {
            close(fd);
            continue;
        }
        return fd;
    }
    return -1;
}

static int db_sync_wait(int fd, short events, uint64_t deadline) {
    for (;;) {
        uint64_t now = db_sync_now_ms();
        if (now >= deadline) return -1;
        uint64_t rem = deadline - now;
        int timeout_ms = rem > (uint64_t)INT_MAX ? INT_MAX : (int)rem;
        struct pollfd pfd = {.fd = fd, .events = events};
        int rc = poll(&pfd, 1, timeout_ms);
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0 || (pfd.revents & (POLLERR | POLLNVAL))) return -1;
        return 0;
    }
}

/**
 * @brief Write exactly the requested number of bytes to a socket.
 * @param fd Connected socket descriptor.
 * @param buf Source buffer to write.
 * @param len Number of bytes to send.
 * @return 0 on success, or -1 on short/failed writes.
 */
static int db_sync_write_all(int fd, const void *buf, size_t len, uint64_t deadline) {
    const unsigned char *p = (const unsigned char *)buf;
    while (len > 0) {
        if (db_sync_wait(fd, POLLOUT, deadline) != 0) return -1;
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) return -1;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

/**
 * @brief Read exactly the requested number of bytes from a socket.
 * @param fd Connected socket descriptor.
 * @param buf Destination buffer to fill.
 * @param len Number of bytes to read.
 * @return 0 on success, or -1 on short/failed reads.
 */
static int read_all(int fd, void *buf, size_t len, uint64_t deadline) {
    unsigned char *p = (unsigned char *)buf;
    while (len > 0) {
        if (db_sync_wait(fd, POLLIN, deadline) != 0) return -1;
        ssize_t n = read(fd, p, len);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) return -1;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static int db_sync_mac(const unsigned char key[DB_SYNC_KEY_LEN], const char *domain,
                       const unsigned char client_nonce[DB_SYNC_NONCE_LEN],
                       const unsigned char server_nonce[DB_SYNC_NONCE_LEN],
                       const unsigned char *data, size_t data_len,
                       unsigned char out[DB_SYNC_MAC_LEN]) {
    HMAC_CTX *mac = HMAC_CTX_new();
    if (!mac) return -1;
    unsigned int out_len = 0;
    int ok = HMAC_Init_ex(mac, key, DB_SYNC_KEY_LEN, EVP_sha256(), NULL) == 1 &&
             HMAC_Update(mac, (const unsigned char *)domain, strlen(domain)) == 1 &&
             HMAC_Update(mac, client_nonce, DB_SYNC_NONCE_LEN) == 1 &&
             HMAC_Update(mac, server_nonce, DB_SYNC_NONCE_LEN) == 1 &&
             (!data_len || HMAC_Update(mac, data, data_len) == 1) &&
             HMAC_Final(mac, out, &out_len) == 1 && out_len == DB_SYNC_MAC_LEN;
    HMAC_CTX_free(mac);
    return ok ? 0 : -1;
}

typedef struct {
    int fd;
    struct in_addr ip;
    uint64_t deadline;
    unsigned char server_nonce[DB_SYNC_NONCE_LEN];
    unsigned char challenge[4 + DB_SYNC_NONCE_LEN];
    size_t challenge_sent;
    unsigned char hello[4 + DB_SYNC_NONCE_LEN + DB_SYNC_MAC_LEN];
    size_t hello_got;
} db_sync_pending_t;

static void db_sync_close_pending(db_sync_pending_t *pending, size_t *count, size_t idx) {
    close(pending[idx].fd);
    pending[idx] = pending[*count - 1];
    (*count)--;
}

static size_t db_sync_count_ip(const db_sync_pending_t *pending, size_t count, struct in_addr ip) {
    size_t n = 0;
    for (size_t i = 0; i < count; i++) {
        if (pending[i].ip.s_addr == ip.s_addr) n++;
    }
    return n;
}

/**
 * @brief Serialize and encrypt a SQLite database, then serve it to one TCP client.
 *
 * Uses a server-initiated challenge-response handshake (magic + fresh
 * server_nonce sent immediately) with HKDF-derived subkeys, and polls
 * pending unauthenticated clients concurrently with per-IP limits so
 * stalling peers cannot exhaust the serve window (#1703).
 *
 * @param db SQLite connection whose main database should be transferred.
 * @param ctx Encryption context used to seal the serialized bytes.
 * @param port TCP port to listen on, or the default when <= 0.
 * @return CWIST_DB_SYNC_OK on success, or a protocol/network/crypto error code.
 */
int cwist_db_sync_serve(sqlite3 *db, const cwist_db_crypt_ctx_t *ctx, int port) {
    if (!db || !ctx) return CWIST_DB_SYNC_ERR_ARGS;
    if (port <= 0) port = CWIST_DB_SYNC_DEFAULT_PORT;
    if (port > 65535) return CWIST_DB_SYNC_ERR_ARGS;

    db_sync_keys_t keys;
    if (db_sync_derive_keys(ctx, &keys) != 0) return CWIST_DB_SYNC_ERR_CRYPTO;

    /* 1. Serialise the database to a byte buffer. */
    sqlite3_int64 db_size = 0;
    unsigned char *db_bytes = sqlite3_serialize(db, "main", &db_size, 0);
    if (!db_bytes || db_size <= 0) {
        fprintf(stderr, "[db_sync] serialize failed\n");
        OPENSSL_cleanse(&keys, sizeof(keys));
        return CWIST_DB_SYNC_ERR_MEM;
    }

    /* 2. Seal the bytes. */
    size_t blob_len = 0;
    unsigned char *blob = cwist_db_crypt_seal(ctx, db_bytes, (size_t)db_size, &blob_len);
    OPENSSL_cleanse(db_bytes, (size_t)db_size);
    sqlite3_free(db_bytes);

    if (!blob) {
        fprintf(stderr, "[db_sync] seal failed\n");
        OPENSSL_cleanse(&keys, sizeof(keys));
        return CWIST_DB_SYNC_ERR_CRYPTO;
    }

    /* 3. Create a non-blocking listening TCP socket. */
    int srv_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (srv_fd < 0) {
        cwist_free(blob);
        OPENSSL_cleanse(&keys, sizeof(keys));
        return CWIST_DB_SYNC_ERR_NET;
    }

    int opt = 1;
    setsockopt(srv_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((uint16_t)port);

    if (bind(srv_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "[db_sync] bind port %d failed: %s\n", port, strerror(errno));
        close(srv_fd);
        cwist_free(blob);
        OPENSSL_cleanse(&keys, sizeof(keys));
        return CWIST_DB_SYNC_ERR_NET;
    }

    if (listen(srv_fd, 16) < 0 || db_sync_set_nonblock(srv_fd, true) != 0) {
        close(srv_fd);
        cwist_free(blob);
        OPENSSL_cleanse(&keys, sizeof(keys));
        return CWIST_DB_SYNC_ERR_NET;
    }

    uint64_t deadline = db_sync_now_ms() + CWIST_DB_SYNC_TIMEOUT_SEC * 1000;
    db_sync_pending_t pending[CWIST_DB_SYNC_MAX_PENDING];
    size_t pending_count = 0;

    int cli_fd = -1;
    unsigned char client_nonce[DB_SYNC_NONCE_LEN];
    unsigned char server_nonce[DB_SYNC_NONCE_LEN];

    while (cli_fd < 0) {
        uint64_t now = db_sync_now_ms();
        if (now >= deadline) break;

        /* Reap expired pending handshakes. */
        for (size_t i = 0; i < pending_count;) {
            if (now >= pending[i].deadline) {
                db_sync_close_pending(pending, &pending_count, i);
            } else {
                i++;
            }
        }

        uint64_t next_timeout = deadline;
        for (size_t i = 0; i < pending_count; i++) {
            if (pending[i].deadline < next_timeout) next_timeout = pending[i].deadline;
        }
        uint64_t rem = (next_timeout > now) ? (next_timeout - now) : 0;
        int timeout_ms = rem > (uint64_t)INT_MAX ? INT_MAX : (int)rem;

        struct pollfd pfds[1 + CWIST_DB_SYNC_MAX_PENDING];
        nfds_t nfds = 0;
        bool watch_srv = (pending_count < CWIST_DB_SYNC_MAX_PENDING);
        if (watch_srv) {
            pfds[nfds].fd = srv_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        size_t base_idx = nfds;
        for (size_t i = 0; i < pending_count; i++) {
            pfds[nfds].fd = pending[i].fd;
            pfds[nfds].events =
                (pending[i].challenge_sent < sizeof(pending[i].challenge)) ? POLLOUT : POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int rc = poll(pfds, nfds, timeout_ms);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (watch_srv && (pfds[0].revents & (POLLERR | POLLNVAL))) {
            break;
        }

        /* Accept new pending clients up to global and per-IP caps. */
        if (watch_srv && (pfds[0].revents & POLLIN)) {
            while (pending_count < CWIST_DB_SYNC_MAX_PENDING) {
                struct sockaddr_in peer;
                socklen_t peer_len = sizeof(peer);
                int fd = accept(srv_fd, (struct sockaddr *)&peer, &peer_len);
                if (fd < 0) break;
                if (db_sync_count_ip(pending, pending_count, peer.sin_addr) >=
                        CWIST_DB_SYNC_MAX_PER_IP ||
                    db_sync_set_nonblock(fd, true) != 0 || db_sync_configure_socket(fd) != 0) {
                    close(fd);
                    continue;
                }
                db_sync_pending_t *p = &pending[pending_count];
                memset(p, 0, sizeof(*p));
                p->fd = fd;
                p->ip = peer.sin_addr;
                uint64_t p_deadline = db_sync_now_ms() + CWIST_DB_SYNC_HELLO_TIMEOUT_MS;
                p->deadline = p_deadline < deadline ? p_deadline : deadline;
                if (RAND_bytes(p->server_nonce, sizeof(p->server_nonce)) != 1) {
                    close(fd);
                    continue;
                }
                memcpy(p->challenge, SYNC_MAGIC, 4);
                memcpy(p->challenge + 4, p->server_nonce, DB_SYNC_NONCE_LEN);
                pending_count++;
            }
        }

        /* Advance pending handshakes (iterate backwards so removal is O(1)). */
        size_t polled_pending = nfds - base_idx;
        for (size_t i = polled_pending; i > 0; i--) {
            size_t idx = i - 1;
            short rev = pfds[base_idx + idx].revents;
            if (!rev) continue;
            if (rev & (POLLERR | POLLNVAL)) {
                db_sync_close_pending(pending, &pending_count, idx);
                continue;
            }
            db_sync_pending_t *p = &pending[idx];
            if (p->challenge_sent < sizeof(p->challenge)) {
                if (rev & POLLOUT) {
                    ssize_t n = send(p->fd, p->challenge + p->challenge_sent,
                                     sizeof(p->challenge) - p->challenge_sent, MSG_NOSIGNAL);
                    if (n > 0) {
                        p->challenge_sent += (size_t)n;
                    } else if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
                        continue;
                    } else {
                        db_sync_close_pending(pending, &pending_count, idx);
                    }
                } else if (rev & POLLHUP) {
                    db_sync_close_pending(pending, &pending_count, idx);
                }
            } else if (rev & (POLLIN | POLLHUP)) {
                ssize_t n = read(p->fd, p->hello + p->hello_got, sizeof(p->hello) - p->hello_got);
                if (n > 0) {
                    p->hello_got += (size_t)n;
                    if (p->hello_got == sizeof(p->hello)) {
                        unsigned char expected[DB_SYNC_MAC_LEN];
                        if (memcmp(p->hello, SYNC_MAGIC, 4) == 0 &&
                            db_sync_mac(keys.keys[DB_SYNC_KEY_CLIENT], "CWSY client",
                                        p->hello + 4, p->server_nonce, NULL, 0, expected) == 0 &&
                            CRYPTO_memcmp(expected, p->hello + 4 + DB_SYNC_NONCE_LEN,
                                          DB_SYNC_MAC_LEN) == 0) {
                            cli_fd = p->fd;
                            memcpy(client_nonce, p->hello + 4, DB_SYNC_NONCE_LEN);
                            memcpy(server_nonce, p->server_nonce, DB_SYNC_NONCE_LEN);
                            pending[idx] = pending[pending_count - 1];
                            pending_count--;
                            break;
                        }
                        db_sync_close_pending(pending, &pending_count, idx);
                    }
                } else if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
                    continue;
                } else {
                    db_sync_close_pending(pending, &pending_count, idx);
                }
            }
        }
    }

    for (size_t i = 0; i < pending_count; i++) close(pending[i].fd);
    close(srv_fd);
    if (cli_fd < 0) {
        cwist_free(blob);
        OPENSSL_cleanse(&keys, sizeof(keys));
        return CWIST_DB_SYNC_ERR_PROTO;
    }

    unsigned char server_auth[DB_SYNC_MAC_LEN];
    unsigned char blob_auth[DB_SYNC_MAC_LEN];
    unsigned char len_buf[8];
    for (int i = 0; i < 8; i++) len_buf[i] = (unsigned char)((uint64_t)blob_len >> (8 * i));
    if (db_sync_mac(keys.keys[DB_SYNC_KEY_SERVER], "CWSY server", client_nonce, server_nonce,
                    len_buf, sizeof(len_buf), server_auth) != 0 ||
        db_sync_mac(keys.keys[DB_SYNC_KEY_BLOB], "CWSY blob", client_nonce, server_nonce, blob,
                    blob_len, blob_auth) != 0) {
        close(cli_fd);
        cwist_free(blob);
        OPENSSL_cleanse(&keys, sizeof(keys));
        return CWIST_DB_SYNC_ERR_CRYPTO;
    }
    OPENSSL_cleanse(&keys, sizeof(keys));

    deadline = db_sync_now_ms() + CWIST_DB_SYNC_TIMEOUT_SEC * 1000;
    if (db_sync_write_all(cli_fd, server_auth, sizeof(server_auth), deadline) < 0 ||
        db_sync_write_all(cli_fd, len_buf, sizeof(len_buf), deadline) < 0 ||
        db_sync_write_all(cli_fd, blob, blob_len, deadline) < 0 ||
        db_sync_write_all(cli_fd, blob_auth, sizeof(blob_auth), deadline) < 0) {
        close(cli_fd);
        cwist_free(blob);
        return CWIST_DB_SYNC_ERR_NET;
    }

    close(cli_fd);
    cwist_free(blob);
    return CWIST_DB_SYNC_OK;
}

/**
 * @brief Connect to a sync server, download the encrypted snapshot, and decrypt it.
 * @param host Remote host name or address to connect to.
 * @param port Remote TCP port, or the default when <= 0.
 * @param ctx Encryption context used to decrypt the transferred blob.
 * @param out_bytes Output pointer that receives the decrypted SQLite image.
 * @param out_len Output pointer that receives the decrypted byte count.
 * @return CWIST_DB_SYNC_OK on success, or a protocol/network/crypto error code.
 */
int cwist_db_sync_pull(const char *host, int port, const cwist_db_crypt_ctx_t *ctx,
                       unsigned char **out_bytes, size_t *out_len) {
    if (!host || !ctx || !out_bytes || !out_len) return CWIST_DB_SYNC_ERR_ARGS;
    if (port <= 0) port = CWIST_DB_SYNC_DEFAULT_PORT;
    if (port > 65535) return CWIST_DB_SYNC_ERR_ARGS;
    uint64_t deadline = db_sync_now_ms() + CWIST_DB_SYNC_TIMEOUT_SEC * 1000;

    db_sync_keys_t keys;
    if (db_sync_derive_keys(ctx, &keys) != 0) return CWIST_DB_SYNC_ERR_CRYPTO;

    /* 1. Resolve host. */
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
        fprintf(stderr, "[db_sync] getaddrinfo failed for %s\n", host);
        OPENSSL_cleanse(&keys, sizeof(keys));
        return CWIST_DB_SYNC_ERR_NET;
    }

    /* 2. Connect. */
    int fd = db_sync_connect(res, deadline);
    freeaddrinfo(res);
    if (fd < 0) {
        fprintf(stderr, "[db_sync] connect to %s:%d failed\n", host, port);
        OPENSSL_cleanse(&keys, sizeof(keys));
        return CWIST_DB_SYNC_ERR_NET;
    }

    /* 3. Read server challenge (magic + fresh server_nonce). */
    unsigned char challenge[4 + DB_SYNC_NONCE_LEN];
    if (read_all(fd, challenge, sizeof(challenge), deadline) < 0 ||
        memcmp(challenge, SYNC_MAGIC, 4) != 0) {
        close(fd);
        OPENSSL_cleanse(&keys, sizeof(keys));
        return CWIST_DB_SYNC_ERR_PROTO;
    }
    unsigned char server_nonce[DB_SYNC_NONCE_LEN];
    memcpy(server_nonce, challenge + 4, DB_SYNC_NONCE_LEN);

    /* 4. Send challenge-bound client hello. */
    unsigned char client_nonce[DB_SYNC_NONCE_LEN];
    unsigned char client_auth[DB_SYNC_MAC_LEN];
    if (RAND_bytes(client_nonce, sizeof(client_nonce)) != 1 ||
        db_sync_mac(keys.keys[DB_SYNC_KEY_CLIENT], "CWSY client", client_nonce, server_nonce, NULL,
                    0, client_auth) != 0) {
        close(fd);
        OPENSSL_cleanse(&keys, sizeof(keys));
        return CWIST_DB_SYNC_ERR_CRYPTO;
    }
    if (db_sync_write_all(fd, SYNC_MAGIC, 4, deadline) < 0 ||
        db_sync_write_all(fd, client_nonce, sizeof(client_nonce), deadline) < 0 ||
        db_sync_write_all(fd, client_auth, sizeof(client_auth), deadline) < 0) {
        close(fd);
        OPENSSL_cleanse(&keys, sizeof(keys));
        return CWIST_DB_SYNC_ERR_NET;
    }

    unsigned char server_auth[DB_SYNC_MAC_LEN];
    unsigned char expected[DB_SYNC_MAC_LEN];
    unsigned char len_buf[8];
    if (read_all(fd, server_auth, sizeof(server_auth), deadline) < 0 ||
        read_all(fd, len_buf, sizeof(len_buf), deadline) < 0 ||
        db_sync_mac(keys.keys[DB_SYNC_KEY_SERVER], "CWSY server", client_nonce, server_nonce,
                    len_buf, sizeof(len_buf), expected) != 0 ||
        CRYPTO_memcmp(expected, server_auth, DB_SYNC_MAC_LEN) != 0) {
        close(fd);
        OPENSSL_cleanse(&keys, sizeof(keys));
        return CWIST_DB_SYNC_ERR_PROTO;
    }
    uint64_t blob_len_u64 = 0;
    for (int i = 0; i < 8; i++) blob_len_u64 |= ((uint64_t)len_buf[i]) << (8 * i);
    if (blob_len_u64 == 0) {
        close(fd);
        OPENSSL_cleanse(&keys, sizeof(keys));
        return CWIST_DB_SYNC_ERR_PROTO;
    }

    if (blob_len_u64 > CWIST_DB_SYNC_MAX_BLOB_SIZE || blob_len_u64 > (uint64_t)SIZE_MAX) {
        fprintf(stderr, "[db_sync] blob_len %" PRIu64 " exceeds limit\n", blob_len_u64);
        close(fd);
        OPENSSL_cleanse(&keys, sizeof(keys));
        return CWIST_DB_SYNC_ERR_PROTO;
    }
    size_t blob_len = (size_t)blob_len_u64;
    unsigned char *blob = (unsigned char *)cwist_alloc(blob_len);
    if (!blob) {
        close(fd);
        OPENSSL_cleanse(&keys, sizeof(keys));
        return CWIST_DB_SYNC_ERR_MEM;
    }

    /* 5. Read the snapshot and its challenge-bound authentication tag. */
    unsigned char blob_auth[DB_SYNC_MAC_LEN];
    if (read_all(fd, blob, blob_len, deadline) < 0 ||
        read_all(fd, blob_auth, sizeof(blob_auth), deadline) < 0) {
        cwist_free(blob);
        close(fd);
        OPENSSL_cleanse(&keys, sizeof(keys));
        return CWIST_DB_SYNC_ERR_NET;
    }
    close(fd);
    if (db_sync_mac(keys.keys[DB_SYNC_KEY_BLOB], "CWSY blob", client_nonce, server_nonce, blob,
                    blob_len, expected) != 0 ||
        CRYPTO_memcmp(expected, blob_auth, DB_SYNC_MAC_LEN) != 0) {
        cwist_free(blob);
        OPENSSL_cleanse(&keys, sizeof(keys));
        return CWIST_DB_SYNC_ERR_CRYPTO;
    }
    OPENSSL_cleanse(&keys, sizeof(keys));

    /* 6. Decrypt. */
    size_t pt_len = 0;
    unsigned char *pt = cwist_db_crypt_open(ctx, blob, blob_len, &pt_len);
    cwist_free(blob);

    if (!pt) {
        fprintf(stderr, "[db_sync] decrypt failed\n");
        return CWIST_DB_SYNC_ERR_CRYPTO;
    }

    *out_bytes = pt;
    *out_len = pt_len;
    return CWIST_DB_SYNC_OK;
}
