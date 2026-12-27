#define _POSIX_C_SOURCE 200809L
#include <cwist/core/db/pg.h>
#include <cjson/cJSON.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#if defined(CWIST_HAS_LIBPQ)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#endif

static void test_silent_peer_times_out(void) {
#if defined(CWIST_HAS_LIBPQ)
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(bind(listener, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t addr_len = sizeof(addr);
    assert(getsockname(listener, (struct sockaddr *)&addr, &addr_len) == 0);
    assert(listen(listener, 1) == 0);

    char conninfo[256];
    snprintf(conninfo, sizeof(conninfo), "host=127.0.0.1 port=%u dbname=test",
             (unsigned int)ntohs(addr.sin_port));
    time_t started = time(NULL);
    cwist_pg_t *pg = cwist_pg_connect(conninfo);
    time_t elapsed = time(NULL) - started;
    assert(pg == NULL);
    assert(elapsed >= 4 && elapsed <= 8);
    close(listener);
#endif
}

#if defined(CWIST_HAS_LIBPQ)
static bool mock_pg_read_exact(int fd, void *buf, size_t n) {
    unsigned char *p = (unsigned char *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = recv(fd, p + got, n - got, 0);
        if (r <= 0) return false;
        got += (size_t)r;
    }
    return true;
}

static void *mock_pg_tx_leak_server(void *arg) {
    int listener = *(int *)arg;
    int cfd = accept(listener, NULL, NULL);
    /* Close listener immediately so replacement cwist_pg_connect() fails. */
    close(listener);
    if (cfd < 0) return NULL;

    /* Read StartupMessage (or SSLRequest then StartupMessage). */
    for (;;) {
        uint32_t net_len = 0;
        if (!mock_pg_read_exact(cfd, &net_len, 4)) goto out;
        uint32_t len = ntohl(net_len);
        if (len < 8 || len > 4096) goto out;
        unsigned char body[4096];
        if (!mock_pg_read_exact(cfd, body, len - 4)) goto out;
        uint32_t code = ((uint32_t)body[0] << 24) | ((uint32_t)body[1] << 16) |
                        ((uint32_t)body[2] << 8) | (uint32_t)body[3];
        if (code == 80877103U) {
            /* SSLRequest -> reply 'N' (no TLS) and read actual StartupMessage. */
            unsigned char no_ssl = 'N';
            if (send(cfd, &no_ssl, 1, 0) != 1) goto out;
            continue;
        }
        break;
    }

    /* Send AuthenticationOk ('R', len=8, code=0) + ReadyForQuery ('Z', len=5, 'I'). */
    const unsigned char startup_ok[] = {'R', 0, 0, 0, 8, 0, 0, 0, 0, 'Z', 0, 0, 0, 5, 'I'};
    if (send(cfd, startup_ok, sizeof(startup_ok), 0) != (ssize_t)sizeof(startup_ok)) goto out;

    /* Serve Simple Query messages: BEGIN -> ReadyForQuery('T'), ROLLBACK -> Error + ReadyForQuery('E'). */
    for (;;) {
        unsigned char hdr[5];
        if (!mock_pg_read_exact(cfd, hdr, 5)) break;
        uint32_t len = ((uint32_t)hdr[1] << 24) | ((uint32_t)hdr[2] << 16) |
                       ((uint32_t)hdr[3] << 8) | (uint32_t)hdr[4];
        if (len < 4 || len > 4096) break;
        char qbuf[4096];
        if (!mock_pg_read_exact(cfd, qbuf, len - 4)) break;
        if (hdr[0] == 'X') break; /* Terminate */
        if (hdr[0] != 'Q') continue;
        qbuf[len - 5] = '\0';
        if (strstr(qbuf, "BEGIN") != NULL) {
            const unsigned char resp[] = {'C', 0, 0, 0, 10, 'B', 'E', 'G', 'I', 'N', 0,
                                          'Z', 0, 0, 0, 5,  'T'};
            if (send(cfd, resp, sizeof(resp), 0) != (ssize_t)sizeof(resp)) break;
        } else if (strstr(qbuf, "ROLLBACK") != NULL) {
            /* Protocol error leaving TCP open and PQtransactionStatus == PQTRANS_INERROR ('E'). */
            const unsigned char resp[] = {'E', 0,   0,   0,   14,  'M', 'f', 'a', 'i', 'l',
                                          0,   'C', '4', '0', 'P', '0', '1', 0,   0,
                                          'Z', 0,   0,   0,   5,   'E'};
            /* Patch ErrorResponse length (bytes 1..4 = 18). */
            unsigned char err_resp[sizeof(resp)];
            memcpy(err_resp, resp, sizeof(resp));
            err_resp[4] = 18;
            if (send(cfd, err_resp, sizeof(err_resp), 0) != (ssize_t)sizeof(err_resp)) break;
        }
    }
out:
    close(cfd);
    return NULL;
}

static int mock_pg_fork_guard_server(int listener) {
    int cfd = accept(listener, NULL, NULL);
    close(listener);
    if (cfd < 0) return 1;

    int rc = 1;
    bool saw_terminate = false;

    for (;;) {
        uint32_t net_len = 0;
        if (!mock_pg_read_exact(cfd, &net_len, 4)) goto out;
        uint32_t len = ntohl(net_len);
        if (len < 8 || len > 4096) goto out;
        unsigned char body[4096];
        if (!mock_pg_read_exact(cfd, body, len - 4)) goto out;
        uint32_t code = ((uint32_t)body[0] << 24) | ((uint32_t)body[1] << 16) |
                        ((uint32_t)body[2] << 8) | (uint32_t)body[3];
        if (code == 80877103U) {
            unsigned char no_ssl = 'N';
            if (send(cfd, &no_ssl, 1, 0) != 1) goto out;
            continue;
        }
        break;
    }

    const unsigned char startup_ok[] = {'R', 0, 0, 0, 8, 0, 0, 0, 0, 'Z', 0, 0, 0, 5, 'I'};
    if (send(cfd, startup_ok, sizeof(startup_ok), 0) != (ssize_t)sizeof(startup_ok)) goto out;

    for (;;) {
        unsigned char hdr[5];
        if (!mock_pg_read_exact(cfd, hdr, 5)) break;
        uint32_t len = ((uint32_t)hdr[1] << 24) | ((uint32_t)hdr[2] << 16) |
                       ((uint32_t)hdr[3] << 8) | (uint32_t)hdr[4];
        if (len < 4 || len > 4096) goto out;
        char qbuf[4096];
        if (len > 4 && !mock_pg_read_exact(cfd, qbuf, len - 4)) goto out;
        if (hdr[0] == 'X') {
            saw_terminate = true;
            break;
        }
        if (hdr[0] == 'Q') {
            if (len > 4) qbuf[len - 5] = '\0';
            else qbuf[0] = '\0';
            if (strstr(qbuf, "CHILD_FORBIDDEN") != NULL) {
                rc = 2;
                goto out;
            }
            const unsigned char resp[] = {'C', 0, 0, 0, 11, 'S', 'E', 'L', 'E', 'C', 'T', 0,
                                          'Z', 0, 0, 0, 5,  'I'};
            if (send(cfd, resp, sizeof(resp), 0) != (ssize_t)sizeof(resp)) goto out;
        }
    }
    if (saw_terminate) rc = 0;

out:
    close(cfd);
    return rc;
}

static void test_pool_fork_guard(void) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(bind(listener, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t addr_len = sizeof(addr);
    assert(getsockname(listener, (struct sockaddr *)&addr, &addr_len) == 0);
    assert(listen(listener, 1) == 0);

    /* Run mock server in a separate process so the parent stays single-threaded
     * across fork() for TSan safety. */
    fflush(NULL);
    pid_t server_pid = fork();
    assert(server_pid >= 0);
    if (server_pid == 0) {
        _exit(mock_pg_fork_guard_server(listener));
    }
    close(listener);

    char conninfo[256];
    snprintf(conninfo, sizeof(conninfo),
             "host=127.0.0.1 port=%u dbname=test sslmode=disable connect_timeout=2",
             (unsigned int)ntohs(addr.sin_port));
    cwist_pg_pool_t *pool = cwist_pg_pool_create(conninfo, 1);
    assert(pool != NULL);
    cwist_pg_t *held = cwist_pg_pool_acquire(pool);
    assert(held != NULL);

    fflush(NULL);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        int ok = 1;
        if (cwist_pg_pool_acquire(pool) != NULL) ok = 0;
        cwist_error_t cerr = cwist_pg_pool_exec(pool, "SELECT 'CHILD_FORBIDDEN';");
        if (cwist_error_is_ok(&cerr)) ok = 0;
        cJSON *rows = (cJSON *)1;
        cerr = cwist_pg_pool_exec_params(pool, "SELECT 'CHILD_FORBIDDEN';", 0, NULL, &rows);
        if (cwist_error_is_ok(&cerr) || rows != NULL) ok = 0;
        cwist_pg_pool_release(pool, held);
        cwist_pg_pool_destroy(pool);
        _exit(ok ? 0 : 1);
    }

    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* Parent connection must still be usable and receive a clean Terminate on destroy. */
    cwist_pg_pool_release(pool, held);
    cwist_error_t err = cwist_pg_pool_exec(pool, "SELECT 1;");
    assert(cwist_error_is_ok(&err));
    cwist_pg_pool_destroy(pool);

    int server_status = 0;
    assert(waitpid(server_pid, &server_status, 0) == server_pid);
    assert(WIFEXITED(server_status) && WEXITSTATUS(server_status) == 0);
}

static void test_pool_release_aborts_dirty_tx_when_reconnect_fails(void) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(bind(listener, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t addr_len = sizeof(addr);
    assert(getsockname(listener, (struct sockaddr *)&addr, &addr_len) == 0);
    assert(listen(listener, 1) == 0);

    pthread_t tid;
    assert(pthread_create(&tid, NULL, mock_pg_tx_leak_server, &listener) == 0);

    char conninfo[256];
    snprintf(conninfo, sizeof(conninfo),
             "host=127.0.0.1 port=%u dbname=test sslmode=disable connect_timeout=1",
             (unsigned int)ntohs(addr.sin_port));
    cwist_pg_pool_t *pool = cwist_pg_pool_create(conninfo, 1);
    assert(pool != NULL);

    cwist_pg_t *conn = cwist_pg_pool_acquire(pool);
    assert(conn != NULL);
    cwist_error_t err = cwist_pg_begin(conn);
    assert(cwist_error_is_ok(&err));

    /* Release while in transaction; mock fails ROLLBACK and listener is closed
     * so replacement connect also fails. The pool must abort the dirty PGconn
     * rather than returning it to idle_slots (#1895). */
    cwist_pg_pool_release(pool, conn);
    assert(!cwist_pg_is_connected(conn));

    /* Next acquire must not hand out the dirty connection. */
    assert(cwist_pg_pool_acquire(pool) == NULL);

    cwist_pg_pool_destroy(pool);
    pthread_join(tid, NULL);
}
#endif

int main(void) {
#if defined(CWIST_HAS_LIBPQ)
    /* Run before spawning any threads so TSan permits fork(). */
    test_pool_fork_guard();
#endif

    /* Invalid conninfo / NULL handling */
    assert(cwist_pg_connect(NULL) == NULL);
    assert(cwist_pg_connect("") == NULL);

    /* Connection to unreachable dummy port should fail gracefully without crashing */
    cwist_pg_t *pg = cwist_pg_connect("host=127.0.0.1 port=65432 dbname=nonexistent connect_timeout=1");
    assert(pg == NULL);
    test_silent_peer_times_out();
#if defined(CWIST_HAS_LIBPQ)
    test_pool_release_aborts_dirty_tx_when_reconnect_fails();
#endif

    /* Disconnect NULL is safe */
    cwist_pg_disconnect(NULL);
    assert(!cwist_pg_is_connected(NULL));
    assert(!cwist_pg_ping(NULL));
    cwist_pg_set_timeout_ms(NULL, 5000);
    cwist_pg_set_timeout_ms(NULL, 0);
    cwist_pg_set_timeout_ms(NULL, -1);

    /* NULL pg handle for query operations should return invalid param */
    cwist_error_t err = cwist_pg_exec(NULL, "SELECT 1;");
    assert(!cwist_error_is_ok(&err));

    cJSON *rows = NULL;
    err = cwist_pg_exec_params(NULL, "SELECT $1::text;", 0, NULL, &rows);
    assert(!cwist_error_is_ok(&err));
    assert(rows == NULL);
#if defined(CWIST_HAS_LIBPQ)
    err = cwist_pg_exec_params(NULL, "SELECT $1::text;", -1, NULL, &rows);
    assert(err.error.err_i16 == CWIST_ERROR_INVALID_PARAM && rows == NULL);
    err = cwist_pg_exec_params(NULL, "SELECT $1::text;", 1, NULL, &rows);
    assert(err.error.err_i16 == CWIST_ERROR_INVALID_PARAM && rows == NULL);
#endif

    err = cwist_pg_begin(NULL);
    assert(!cwist_error_is_ok(&err));

    err = cwist_pg_commit(NULL);
    assert(!cwist_error_is_ok(&err));

    err = cwist_pg_rollback(NULL);
    assert(!cwist_error_is_ok(&err));

    assert(cwist_pg_last_error(NULL) != NULL);

    /* Connection pool validation and NULL safety */
    assert(cwist_pg_pool_create(NULL, 2) == NULL);
    assert(cwist_pg_pool_create("", 2) == NULL);
    assert(cwist_pg_pool_create("host=127.0.0.1 port=65432 dbname=nonexistent", 0) == NULL);
    assert(cwist_pg_pool_create("host=127.0.0.1 port=65432 dbname=nonexistent connect_timeout=1", 2) == NULL);

    cwist_pg_pool_destroy(NULL);
    assert(cwist_pg_pool_acquire(NULL) == NULL);
    cwist_pg_pool_release(NULL, NULL);

    err = cwist_pg_pool_exec(NULL, "SELECT 1;");
    assert(!cwist_error_is_ok(&err));
    err = cwist_pg_pool_exec(NULL, NULL);
    assert(!cwist_error_is_ok(&err));

    rows = (cJSON *)1;
    err = cwist_pg_pool_exec_params(NULL, "SELECT $1::text;", 0, NULL, &rows);
    assert(!cwist_error_is_ok(&err));
    assert(rows == NULL);
    err = cwist_pg_pool_exec_params(NULL, "SELECT $1::text;", -1, NULL, &rows);
    assert(!cwist_error_is_ok(&err));
    assert(rows == NULL);
    err = cwist_pg_pool_exec_params(NULL, "SELECT $1::text;", 1, NULL, &rows);
    assert(!cwist_error_is_ok(&err));
    assert(rows == NULL);

    puts("test_pg: all passed");
    return 0;
}
