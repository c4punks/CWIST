#define _POSIX_C_SOURCE 200809L
#include <cwist/core/db/mysql.h>
#include <cjson/cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#if defined(CWIST_HAS_MYSQL)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#endif

static void test_silent_peer_times_out(void) {
#if defined(CWIST_HAS_MYSQL)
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
    snprintf(conninfo, sizeof(conninfo), "host=127.0.0.1 port=%u user=root dbname=test",
             (unsigned int)ntohs(addr.sin_port));
    time_t started = time(NULL);
    cwist_mysql_t *mysql = cwist_mysql_connect(conninfo);
    time_t elapsed = time(NULL) - started;
    assert(mysql == NULL);
    assert(elapsed >= 4 && elapsed <= 8);
    close(listener);
#endif
}

static void test_kv_defaults_preserved(void) {
#if defined(CWIST_HAS_MYSQL)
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

    /* Omit host= and user= so defaults ("127.0.0.1" / "root") must be preserved. */
    char conninfo[256];
    snprintf(conninfo, sizeof(conninfo), "port=%u connect_timeout=1 dbname=test",
             (unsigned int)ntohs(addr.sin_port));
    cwist_mysql_t *mysql = cwist_mysql_connect(conninfo);
    assert(mysql == NULL);

    struct pollfd pfd = {.fd = listener, .events = POLLIN};
    assert(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN));
    int accepted = accept(listener, NULL, NULL);
    if (accepted >= 0) close(accepted);
    close(listener);
#endif
}

static void test_pool_fork_guard(void) {
#if defined(CWIST_HAS_MYSQL)
    /* Opt-in live check: MySQL/MariaDB auth negotiation varies across client libs. */
    const char *conninfo = getenv("CWIST_TEST_MYSQL_CONNINFO");
    if (!conninfo || conninfo[0] == '\0') return;
    cwist_mysql_pool_t *pool = cwist_mysql_pool_create(conninfo, 1);
    assert(pool != NULL);
    cwist_mysql_t *held = cwist_mysql_pool_acquire(pool);
    assert(held != NULL);

    fflush(NULL);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        int ok = 1;
        if (cwist_mysql_pool_acquire(pool) != NULL) ok = 0;
        cwist_error_t cerr = cwist_mysql_pool_exec(pool, "SELECT 1;");
        if (cwist_error_is_ok(&cerr)) ok = 0;
        cJSON *rows = (cJSON *)1;
        cerr = cwist_mysql_pool_exec_params(pool, "SELECT 1;", 0, NULL, &rows);
        if (cwist_error_is_ok(&cerr) || rows != NULL) ok = 0;
        cwist_mysql_pool_release(pool, held);
        cwist_mysql_pool_destroy(pool);
        _exit(ok ? 0 : 1);
    }

    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    cwist_mysql_pool_release(pool, held);
    cwist_error_t err = cwist_mysql_pool_exec(pool, "SELECT 1;");
    assert(cwist_error_is_ok(&err));
    cwist_mysql_pool_destroy(pool);
#endif
}

int main(void) {
    /* Run before any threads are spawned so TSan permits fork(). */
    test_pool_fork_guard();

    /* Invalid conninfo / NULL handling */
    assert(cwist_mysql_connect(NULL) == NULL);
    assert(cwist_mysql_connect("") == NULL);

    /* Connection to unreachable dummy port should fail gracefully without crashing */
    cwist_mysql_t *mysql =
        cwist_mysql_connect("host=127.0.0.1 port=65432 user=root dbname=nonexistent");
    assert(mysql == NULL);

    /* URI format to unreachable dummy port should also fail gracefully */
    mysql = cwist_mysql_connect("mysql://root:secret@127.0.0.1:65432/nonexistent");
    assert(mysql == NULL);

    const char *invalid[] = {
        "password=\"secret",         "password='secret",        "password=\"secret\"junk",
        "password=secret junk",      "host=127.0.0.1 port=abc", "host=127.0.0.1 port=0",
        "host=127.0.0.1 port=65536",
        "host=127.0.0.1 ssl_mode=INVALID",
        "host=127.0.0.1 ssl_mode=",
        "host=127.0.0.1 charset=utf8;drop",
        "host=127.0.0.1 charset=",
        "host=127.0.0.1 socket=",
        "mysql://root:secret@127.0.0.1:65432/nonexistent?unknown=1",
        "mysql://root:secret@127.0.0.1:65432/nonexistent?ssl_mode=BOGUS",
        "mysql://root:secret@127.0.0.1:65432/nonexistent?charset=bad!name",
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++)
        assert(cwist_mysql_connect(invalid[i]) == NULL);

    /* Valid KV and URI conninfo with ssl_mode, charset, and socket to unreachable targets */
    assert(cwist_mysql_connect("host=127.0.0.1 port=65432 user=root dbname=nonexistent "
                               "ssl_mode=REQUIRED charset=utf8mb4 connect_timeout=1") == NULL);
    assert(cwist_mysql_connect("host=127.0.0.1 port=65432 user=root dbname=nonexistent "
                               "ssl_mode=DISABLED charset=utf8mb4 connect_timeout=1") == NULL);
    assert(cwist_mysql_connect("socket=/tmp/cwist-nonexistent-mysql.sock user=root "
                               "dbname=nonexistent ssl_mode=PREFERRED charset=utf8mb4") == NULL);
    assert(cwist_mysql_connect("mysql://root:secret@127.0.0.1:65432/nonexistent"
                               "?ssl_mode=REQUIRED&charset=utf8mb4&connect_timeout=1") == NULL);
    assert(cwist_mysql_connect("mysql://root@localhost/nonexistent"
                               "?socket=%2Ftmp%2Fcwist-nonexistent-mysql.sock&charset=utf8mb4") == NULL);

    test_silent_peer_times_out();
    test_kv_defaults_preserved();

    /* Disconnect NULL is safe */
    cwist_mysql_disconnect(NULL);
    assert(!cwist_mysql_is_connected(NULL));
    assert(!cwist_mysql_ping(NULL));

    /* NULL mysql handle for query operations should return invalid param */
    cwist_error_t err = cwist_mysql_exec(NULL, "SELECT 1;");
    assert(!cwist_error_is_ok(&err));

    cJSON *rows = NULL;
    err = cwist_mysql_exec_params(NULL, "SELECT ?;", 0, NULL, &rows);
    assert(!cwist_error_is_ok(&err));
    assert(rows == NULL);
#if defined(CWIST_HAS_MYSQL)
    err = cwist_mysql_exec_params(NULL, "SELECT ?;", -1, NULL, &rows);
    assert(err.error.err_i16 == CWIST_ERROR_INVALID_PARAM && rows == NULL);
    err = cwist_mysql_exec_params(NULL, "SELECT ?;", 1, NULL, &rows);
    assert(err.error.err_i16 == CWIST_ERROR_INVALID_PARAM && rows == NULL);
#endif

    err = cwist_mysql_begin(NULL);
    assert(!cwist_error_is_ok(&err));

    err = cwist_mysql_commit(NULL);
    assert(!cwist_error_is_ok(&err));

    err = cwist_mysql_rollback(NULL);
    assert(!cwist_error_is_ok(&err));

    assert(cwist_mysql_last_error(NULL) != NULL);

    /* Connection pool validation and NULL safety */
    assert(cwist_mysql_pool_create(NULL, 2) == NULL);
    assert(cwist_mysql_pool_create("", 2) == NULL);
    assert(cwist_mysql_pool_create("host=127.0.0.1 port=65432 user=root", 0) == NULL);
    assert(cwist_mysql_pool_create("host=127.0.0.1 port=65432 user=root dbname=nonexistent "
                                   "connect_timeout=1", 2) == NULL);

    cwist_mysql_pool_destroy(NULL);
    assert(cwist_mysql_pool_acquire(NULL) == NULL);
    cwist_mysql_pool_release(NULL, NULL);

    err = cwist_mysql_pool_exec(NULL, "SELECT 1;");
    assert(!cwist_error_is_ok(&err));
    err = cwist_mysql_pool_exec(NULL, NULL);
    assert(!cwist_error_is_ok(&err));

    rows = (cJSON *)1;
    err = cwist_mysql_pool_exec_params(NULL, "SELECT ?;", 0, NULL, &rows);
    assert(!cwist_error_is_ok(&err));
    assert(rows == NULL);
    err = cwist_mysql_pool_exec_params(NULL, "SELECT ?;", -1, NULL, &rows);
    assert(!cwist_error_is_ok(&err));
    assert(rows == NULL);
    err = cwist_mysql_pool_exec_params(NULL, "SELECT ?;", 1, NULL, &rows);
    assert(!cwist_error_is_ok(&err));
    assert(rows == NULL);

    puts("test_mysql: all passed");
    return 0;
}
