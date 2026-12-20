#define _POSIX_C_SOURCE 200809L
#include <cwist/net/db_sync/db_sync.h>
#include <cwist/security/db_crypt/db_crypt.h>
#include <sqlite3.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int listener_on_loopback(int *port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(addr);
    assert(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(getsockname(fd, (struct sockaddr *)&addr, &len) == 0);
    assert(listen(fd, 1) == 0);
    *port = ntohs(addr.sin_port);
    return fd;
}

static void derive_sync_keys(const cwist_db_crypt_ctx_t *ctx, unsigned char keys[3][32]) {
    static const unsigned char info[] = "CWIST db_sync v2";
    unsigned char salt[32] = {0};
    unsigned char prk[32];
    unsigned char input[32 + sizeof(info)];
    unsigned int len = 0;
    assert(HMAC(EVP_sha256(), salt, sizeof(salt), ctx->kek, sizeof(ctx->kek), prk, &len) &&
           len == 32);
    for (unsigned int i = 0; i < 3; i++) {
        size_t prefix = (i > 0) ? 32 : 0;
        if (prefix) memcpy(input, keys[i - 1], prefix);
        memcpy(input + prefix, info, sizeof(info) - 1);
        input[prefix + sizeof(info) - 1] = (unsigned char)(i + 1);
        len = 0;
        assert(HMAC(EVP_sha256(), prk, sizeof(prk), input, prefix + sizeof(info), keys[i],
                    &len) &&
               len == 32);
    }
}

static void sync_mac(const unsigned char key[32], const char *domain,
                     const unsigned char client_nonce[32], const unsigned char server_nonce[32],
                     unsigned char out[32]) {
    unsigned int out_len = 0;
    HMAC_CTX *mac = HMAC_CTX_new();
    assert(mac != NULL);
    assert(HMAC_Init_ex(mac, key, 32, EVP_sha256(), NULL) == 1);
    assert(HMAC_Update(mac, (const unsigned char *)domain, strlen(domain)) == 1);
    assert(HMAC_Update(mac, client_nonce, 32) == 1);
    assert(HMAC_Update(mac, server_nonce, 32) == 1);
    assert(HMAC_Final(mac, out, &out_len) == 1 && out_len == 32);
    HMAC_CTX_free(mac);
}

static int connect_loopback(int port, pid_t server_pid, int rcvbuf) {
    struct sockaddr_in addr = {.sin_family = AF_INET,
                               .sin_port = htons((uint16_t)port),
                               .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    for (int i = 0; i < 200; i++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(fd >= 0);
        if (rcvbuf > 0) {
            setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
        }
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) return fd;
        close(fd);
        if (server_pid > 0) {
            int status = 0;
            if (waitpid(server_pid, &status, WNOHANG) == server_pid) {
                return -2; /* child exited before listening (e.g. EADDRINUSE) */
            }
        }
        struct timespec delay = {0, 10000000L};
        nanosleep(&delay, NULL);
    }
    return -1;
}

static void read_exact(int fd, unsigned char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = read(fd, buf + off, len - off);
        assert(n > 0);
        off += (size_t)n;
    }
}

static void test_oversized_blob_is_rejected_before_allocation(void) {
    int port = 0;
    int listener = listener_on_loopback(&port);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int fd = accept(listener, NULL, NULL);
        unsigned char challenge[36] = {0x43, 0x57, 0x53, 0x59};
        memset(challenge + 4, 0x55, 32);
        assert(write(fd, challenge, sizeof(challenge)) == (ssize_t)sizeof(challenge));

        unsigned char hello[68];
        read_exact(fd, hello, sizeof(hello));
        cwist_db_crypt_ctx_t ctx;
        memset(&ctx, 0, sizeof(ctx));
        unsigned char keys[3][32];
        derive_sync_keys(&ctx, keys);
        unsigned char auth[32];
        sync_mac(keys[1], "CWSY server", hello + 4, challenge + 4, auth);
        unsigned char length[8];
        memset(length, 0xff, sizeof(length));
        assert(write(fd, auth, sizeof(auth)) == (ssize_t)sizeof(auth));
        assert(write(fd, length, sizeof(length)) == (ssize_t)sizeof(length));
        close(fd);
        close(listener);
        _exit(0);
    }
    close(listener);

    cwist_db_crypt_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    unsigned char *out = NULL;
    size_t out_len = 0;
    int rc = cwist_db_sync_pull("127.0.0.1", port, &ctx, &out, &out_len);
    assert(rc == CWIST_DB_SYNC_ERR_PROTO);
    assert(out == NULL && out_len == 0);
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* The client resets the connection while the server is still writing the
 * snapshot; the server must report CWIST_DB_SYNC_ERR_NET instead of dying of
 * SIGPIPE. The reset is sent only after the client has read the server_auth,
 * so the server has certainly accepted the hello (issue #951), and the 16 MiB
 * snapshot cannot fit in the socket buffers, so the server is still writing
 * when the RST lands. */
static void test_reset_peer_does_not_raise_sigpipe(void) {
    int port = 0;
    pid_t pid = -1;
    int fd = -1;
    for (int attempt = 0; attempt < 8; attempt++) {
        int listener = listener_on_loopback(&port);
        close(listener);
        pid = fork();
        assert(pid >= 0);
        if (pid == 0) {
            signal(SIGPIPE, SIG_DFL);
            sqlite3 *db = NULL;
            sqlite3_open(":memory:", &db);
            sqlite3_exec(db,
                         "CREATE TABLE items (b BLOB);"
                         "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 128)"
                         " INSERT INTO items SELECT randomblob(131072) FROM c;",
                         NULL, NULL, NULL);
            cwist_db_crypt_ctx_t ctx;
            memset(&ctx, 0x42, sizeof(ctx));
            int rc = cwist_db_sync_serve(db, &ctx, port);
            sqlite3_close(db);
            _exit(rc == CWIST_DB_SYNC_ERR_NET ? 0 : 1);
        }
        fd = connect_loopback(port, pid, 4096);
        if (fd != -2) break;
    }
    assert(fd >= 0);
    unsigned char challenge[36];
    read_exact(fd, challenge, sizeof(challenge));
    assert(memcmp(challenge, "CWSY", 4) == 0);

    unsigned char hello[68] = {0x43, 0x57, 0x53, 0x59};
    cwist_db_crypt_ctx_t ctx;
    memset(&ctx, 0x42, sizeof(ctx));
    unsigned char keys[3][32];
    derive_sync_keys(&ctx, keys);
    sync_mac(keys[0], "CWSY client", hello + 4, challenge + 4, hello + 36);
    assert(write(fd, hello, sizeof(hello)) == (ssize_t)sizeof(hello));

    unsigned char server_auth[32];
    read_exact(fd, server_auth, sizeof(server_auth));
    struct linger reset = {.l_onoff = 1, .l_linger = 0};
    assert(setsockopt(fd, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)) == 0);
    close(fd);

    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void test_authenticated_sync_survives_unauthenticated_client(void) {
    int port = 0;
    pid_t pid = -1;
    int bad = -1;
    cwist_db_crypt_ctx_t ctx;
    memset(&ctx, 0x24, sizeof(ctx));
    for (int attempt = 0; attempt < 8; attempt++) {
        int listener = listener_on_loopback(&port);
        close(listener);
        pid = fork();
        assert(pid >= 0);
        if (pid == 0) {
            sqlite3 *db = NULL;
            assert(sqlite3_open(":memory:", &db) == SQLITE_OK);
            assert(sqlite3_exec(db, "CREATE TABLE items (id INTEGER PRIMARY KEY);", NULL, NULL,
                               NULL) == SQLITE_OK);
            int rc = cwist_db_sync_serve(db, &ctx, port);
            sqlite3_close(db);
            _exit(rc == CWIST_DB_SYNC_OK ? 0 : 1);
        }
        bad = connect_loopback(port, pid, 0);
        if (bad != -2) break;
    }
    assert(bad >= 0);
    const unsigned char magic[4] = {0x43, 0x57, 0x53, 0x59};
    assert(write(bad, magic, sizeof(magic)) == (ssize_t)sizeof(magic));
    close(bad);

    unsigned char *out = NULL;
    size_t out_len = 0;
    assert(cwist_db_sync_pull("127.0.0.1", port, &ctx, &out, &out_len) == CWIST_DB_SYNC_OK);
    assert(out_len >= 16 && memcmp(out, "SQLite format 3", 15) == 0);
    free(out);
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* Multiple silent clients must not stall or block the real replica: with
 * concurrent non-blocking poll() the server immediately serves the valid peer. */
static void test_silent_client_does_not_block_sync(void) {
    int port = 0;
    pid_t pid = -1;
    int silent[3] = {-1, -1, -1};
    cwist_db_crypt_ctx_t ctx;
    memset(&ctx, 0x31, sizeof(ctx));
    for (int attempt = 0; attempt < 8; attempt++) {
        int listener = listener_on_loopback(&port);
        close(listener);
        pid = fork();
        assert(pid >= 0);
        if (pid == 0) {
            sqlite3 *db = NULL;
            assert(sqlite3_open(":memory:", &db) == SQLITE_OK);
            int rc = cwist_db_sync_serve(db, &ctx, port);
            sqlite3_close(db);
            _exit(rc == CWIST_DB_SYNC_OK ? 0 : 1);
        }
        silent[0] = connect_loopback(port, pid, 0);
        if (silent[0] != -2) break;
    }
    assert(silent[0] >= 0);
    for (int i = 1; i < 3; i++) {
        silent[i] = connect_loopback(port, pid, 0);
        assert(silent[i] >= 0);
    }
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    unsigned char *out = NULL;
    size_t out_len = 0;
    assert(cwist_db_sync_pull("127.0.0.1", port, &ctx, &out, &out_len) == CWIST_DB_SYNC_OK);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    free(out);
    assert(t1.tv_sec - t0.tv_sec < 3);
    for (int i = 0; i < 3; i++) close(silent[i]);
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* A replayed client hello computed against a stale server_nonce must fail. */
static void test_replayed_hello_rejected(void) {
    int port = 0;
    pid_t pid = -1;
    int replay = -1;
    cwist_db_crypt_ctx_t ctx;
    memset(&ctx, 0x77, sizeof(ctx));
    for (int attempt = 0; attempt < 8; attempt++) {
        int listener = listener_on_loopback(&port);
        close(listener);
        pid = fork();
        assert(pid >= 0);
        if (pid == 0) {
            sqlite3 *db = NULL;
            assert(sqlite3_open(":memory:", &db) == SQLITE_OK);
            int rc = cwist_db_sync_serve(db, &ctx, port);
            sqlite3_close(db);
            _exit(rc == CWIST_DB_SYNC_OK ? 0 : 1);
        }
        replay = connect_loopback(port, pid, 0);
        if (replay != -2) break;
    }
    assert(replay >= 0);
    unsigned char challenge[36];
    read_exact(replay, challenge, sizeof(challenge));
    unsigned char stale_server_nonce[32] = {0};
    unsigned char hello[68] = {0x43, 0x57, 0x53, 0x59};
    unsigned char keys[3][32];
    derive_sync_keys(&ctx, keys);
    sync_mac(keys[0], "CWSY client", hello + 4, stale_server_nonce, hello + 36);
    assert(write(replay, hello, sizeof(hello)) == (ssize_t)sizeof(hello));
    unsigned char probe;
    assert(read(replay, &probe, 1) == 0);
    close(replay);

    unsigned char *out = NULL;
    size_t out_len = 0;
    assert(cwist_db_sync_pull("127.0.0.1", port, &ctx, &out, &out_len) == CWIST_DB_SYNC_OK);
    free(out);
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main(void) {
    test_oversized_blob_is_rejected_before_allocation();
    test_silent_client_does_not_block_sync();
    test_reset_peer_does_not_raise_sigpipe();
    test_authenticated_sync_survives_unauthenticated_client();
    test_replayed_hello_rejected();
    puts("test_db_sync: OK");
    return 0;
}
