/**
 * @file test_rdbms_auto_mount.c
 * @brief Unit tests for RDBMS auto-detection and runtime mounting.
 */

#include <assert.h>
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cwist/sys/app/app.h>

static void test_null_app(void) {
    bool ok = cwist_app_auto_rdbms(NULL, 5432);
    assert(!ok);
    printf("PASS: null app returns false\n");
}

static void test_unbound_port(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);

    /* Use a port that is extremely unlikely to be bound */
    bool ok = cwist_app_auto_rdbms(app, 54320);
    assert(!ok);
    assert(app->rdbms == NULL);

    cwist_app_destroy(app);
    printf("PASS: unbound port returns false and leaves rdbms NULL\n");
}

static void test_probe_unbound_port(void) {
    cwist_rdbms_provider_t p = cwist_rdbms_probe_port(54320);
    assert(p == CWIST_RDBMS_NONE);
    printf("PASS: probe on unbound port returns NONE\n");
}

static void test_double_mount(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);

    /* Manually mount once */
    bool ok = cwist_rdbms_mount_runtime(app, CWIST_RDBMS_POSTGRES, 5432);
    assert(ok);
    assert(app->rdbms != NULL);
    assert(app->rdbms->provider == CWIST_RDBMS_POSTGRES);
    assert(app->rdbms->port == 5432);
    assert(app->rdbms->ready == true);

    /* Second mount should succeed (idempotent) */
    ok = cwist_rdbms_mount_runtime(app, CWIST_RDBMS_MYSQL, 3306);
    assert(ok);
    /* Existing runtime should be left untouched */
    assert(app->rdbms->provider == CWIST_RDBMS_POSTGRES);
    assert(app->rdbms->port == 5432);

    cwist_app_destroy(app);
    printf("PASS: double mount is idempotent\n");
}

static void test_invalid_inputs(void) {
    const int ports[] = {-1, 0, 65536, 100000};
    for (size_t i = 0; i < sizeof(ports) / sizeof(ports[0]); i++)
        assert(cwist_rdbms_probe_port(ports[i]) == CWIST_RDBMS_NONE);

    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    assert(!cwist_rdbms_mount_runtime(app, CWIST_RDBMS_NONE, 5432));
    assert(!cwist_rdbms_mount_runtime(app, (cwist_rdbms_provider_t)99, 5432));
    for (size_t i = 0; i < sizeof(ports) / sizeof(ports[0]); i++)
        assert(!cwist_rdbms_mount_runtime(app, CWIST_RDBMS_POSTGRES, ports[i]));
    assert(app->rdbms == NULL);
    cwist_app_destroy(app);
}

static void test_public_api_declaration(void) {
    /* Ensure the public header declares the function and the struct field */
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    (void)app->rdbms; /* void* in public header */
    cwist_app_destroy(app);
    printf("PASS: public API field accessible\n");
}

#ifdef CWIST_TEST_WRAP
static _Atomic int inject_send_eintr;
static _Atomic int inject_recv_eintr;

ssize_t __real_send(int fd, const void *buf, size_t len, int flags);
ssize_t __wrap_send(int fd, const void *buf, size_t len, int flags) {
    if (atomic_exchange(&inject_send_eintr, 0)) {
        errno = EINTR;
        return -1;
    }
    return __real_send(fd, buf, len, flags);
}

ssize_t __real_recv(int fd, void *buf, size_t len, int flags);
ssize_t __wrap_recv(int fd, void *buf, size_t len, int flags) {
    if (atomic_exchange(&inject_recv_eintr, 0)) {
        errno = EINTR;
        return -1;
    }
    return __real_recv(fd, buf, len, flags);
}
#endif

typedef struct {
    int listen_fd;
    uint16_t port;
    pthread_t thread;
} postgres_mock;

static void *postgres_mock_run(void *arg) {
    postgres_mock *mock = arg;
    int fd = accept(mock->listen_fd, NULL, NULL);
    assert(fd >= 0);
    char startup[64];
    ssize_t n = recv(fd, startup, sizeof(startup), 0);
    assert(n > 0);
    assert(send(fd, "R", 1, MSG_NOSIGNAL) == 1);
    close(fd);
    close(mock->listen_fd);
    return NULL;
}

static void test_interrupted_probe(void) {
    postgres_mock mock = {0};
    mock.listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(mock.listen_fd >= 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(mock.listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    assert(getsockname(mock.listen_fd, (struct sockaddr *)&addr, &len) == 0);
    mock.port = ntohs(addr.sin_port);
    assert(listen(mock.listen_fd, 1) == 0);
    assert(pthread_create(&mock.thread, NULL, postgres_mock_run, &mock) == 0);

#ifdef CWIST_TEST_WRAP
    atomic_store(&inject_send_eintr, 1);
    atomic_store(&inject_recv_eintr, 1);
#endif
    assert(cwist_rdbms_probe_port(mock.port) == CWIST_RDBMS_POSTGRES);
    assert(pthread_join(mock.thread, NULL) == 0);
}

/* #1924: PostgreSQL on port 1433 must be detected after probe_mssql() fails
 * and cwist_rdbms_probe_port() reconnects on a fresh socket. */
static void *postgres_on_1433_mock_run(void *arg) {
    postgres_mock *mock = arg;
    /* Connection 1: receives MS-SQL TDS Pre-Login packet (0x12...) -> reject and close. */
    int fd1 = accept(mock->listen_fd, NULL, NULL);
    if (fd1 >= 0) {
        unsigned char first[64];
        ssize_t n = recv(fd1, first, sizeof(first), 0);
        assert(n > 0 && first[0] == 0x12);
        close(fd1);
    }
    /* Connection 2: must be a fresh socket receiving PostgreSQL StartupMessage -> reply 'R'. */
    int fd2 = accept(mock->listen_fd, NULL, NULL);
    if (fd2 >= 0) {
        unsigned char startup[64];
        ssize_t n = recv(fd2, startup, sizeof(startup), 0);
        assert(n >= 8 && startup[4] == 0x00 && startup[5] == 0x03 && startup[6] == 0x00 &&
               startup[7] == 0x00);
        assert(send(fd2, "R", 1, MSG_NOSIGNAL) == 1);
        close(fd2);
    }
    close(mock->listen_fd);
    return NULL;
}

static void test_postgres_fallback_on_port_1433(void) {
    postgres_mock mock = {0};
    mock.listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(mock.listen_fd >= 0);
    int one = 1;
    setsockopt(mock.listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(1433),
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    if (bind(mock.listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        /* Port 1433 already bound or restricted in this environment; skip cleanly. */
        close(mock.listen_fd);
        printf("SKIP: port 1433 unavailable (%s)\n", strerror(errno));
        return;
    }
    mock.port = 1433;
    assert(listen(mock.listen_fd, 4) == 0);
    assert(pthread_create(&mock.thread, NULL, postgres_on_1433_mock_run, &mock) == 0);

    assert(cwist_rdbms_probe_port(1433) == CWIST_RDBMS_POSTGRES);
    assert(pthread_join(mock.thread, NULL) == 0);
    printf("PASS: PostgreSQL fallback on port 1433 reconnects cleanly\n");
}

typedef struct {
    int listen_fd;
    uint16_t port;
    const unsigned char *banner;
    size_t banner_len;
    size_t split_at;
    atomic_int stop;
    pthread_t thread;
} banner_mock;

static void *banner_mock_run(void *arg) {
    banner_mock *mock = arg;
    bool sent_banner = false;
    while (!atomic_load(&mock->stop)) {
        struct pollfd pfd = {.fd = mock->listen_fd, .events = POLLIN};
        int ready = poll(&pfd, 1, 50);
        if (ready <= 0) continue;
        int fd = accept(mock->listen_fd, NULL, NULL);
        if (fd < 0) break;
        if (!sent_banner && mock->banner && mock->banner_len > 0) {
            if (mock->split_at > 0 && mock->split_at < mock->banner_len) {
                ssize_t sent1 = send(fd, mock->banner, mock->split_at, MSG_NOSIGNAL);
                assert(sent1 == (ssize_t)mock->split_at);
                usleep(20000);
                ssize_t sent2 = send(fd, mock->banner + mock->split_at,
                                     mock->banner_len - mock->split_at, MSG_NOSIGNAL);
                assert(sent2 == (ssize_t)(mock->banner_len - mock->split_at));
            } else {
                ssize_t sent = send(fd, mock->banner, mock->banner_len, MSG_NOSIGNAL);
                assert(sent == (ssize_t)mock->banner_len);
            }
            sent_banner = true;
        } else {
            char probe[64];
            (void)recv(fd, probe, sizeof(probe), 0);
        }
        close(fd);
    }
    close(mock->listen_fd);
    return NULL;
}

static cwist_rdbms_provider_t probe_with_banner_split(const unsigned char *banner,
                                                      size_t banner_len, size_t split_at) {
    banner_mock mock = {.banner = banner, .banner_len = banner_len, .split_at = split_at};
    mock.listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(mock.listen_fd >= 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(mock.listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    assert(getsockname(mock.listen_fd, (struct sockaddr *)&addr, &len) == 0);
    mock.port = ntohs(addr.sin_port);
    assert(listen(mock.listen_fd, 4) == 0);
    assert(pthread_create(&mock.thread, NULL, banner_mock_run, &mock) == 0);

    cwist_rdbms_provider_t got = cwist_rdbms_probe_port(mock.port);
    atomic_store(&mock.stop, 1);
    assert(pthread_join(mock.thread, NULL) == 0);
    return got;
}

static cwist_rdbms_provider_t probe_with_banner(const unsigned char *banner, size_t banner_len) {
    return probe_with_banner_split(banner, banner_len, 0);
}

static void test_mysql_handshake_classification(void) {
    /* Valid MySQL v10 initial handshake packet (seq=0, proto=0x0a, "8.0.36\0"). */
    static const unsigned char mysql_pkt[] = {
        0x0b, 0x00, 0x00, 0x00, 0x0a, '8', '.', '0', '.', '3', '6', '\0', 0x01, 0x00, 0x00,
    };
    assert(probe_with_banner(mysql_pkt, sizeof(mysql_pkt)) == CWIST_RDBMS_MYSQL);

    /* Valid MariaDB v10 initial handshake packet. */
    static const unsigned char mariadb_pkt[] = {
        0x17, 0x00, 0x00, 0x00, 0x0a, '5', '.', '5', '.', '5', '-', '1',
        '0',  '.',  '1',  '1',  '-',  'M', 'a', 'r', 'i', 'a', 'D', 'B',
        '\0', 0x02, 0x00,
    };
    assert(probe_with_banner(mariadb_pkt, sizeof(mariadb_pkt)) == CWIST_RDBMS_MARIADB);

    /* "MariaDB" after the server version NUL terminator must not match MariaDB. */
    static const unsigned char mysql_trailing_pkt[] = {
        0x13, 0x00, 0x00, 0x00, 0x0a, '8', '.', '0', '.', '3', '6', '\0',
        'M',  'a',  'r',  'i',  'a',  'D', 'B', '\0',
    };
    assert(probe_with_banner(mysql_trailing_pkt, sizeof(mysql_trailing_pkt)) == CWIST_RDBMS_MYSQL);

    /* Non-MySQL banner whose 5th byte is '\n' (0x0a) must be rejected. */
    static const unsigned char text_banner[] = "HTTP\n1.1 200 OK\r\n";
    assert(probe_with_banner(text_banner, sizeof(text_banner) - 1) == CWIST_RDBMS_NONE);

    /* Non-zero MySQL sequence id in greeting must be rejected. */
    static const unsigned char bad_seq_pkt[] = {
        0x08, 0x00, 0x00, 0x01, 0x0a, '8', '.', '0', '\0',
    };
    assert(probe_with_banner(bad_seq_pkt, sizeof(bad_seq_pkt)) == CWIST_RDBMS_NONE);

    /* Split MySQL greeting before the version NUL must accumulate and pass. */
    assert(probe_with_banner_split(mysql_pkt, sizeof(mysql_pkt), 7) == CWIST_RDBMS_MYSQL);

    /* Unterminated server version string must be rejected. */
    static const unsigned char unterminated_pkt[] = {
        0x07, 0x00, 0x00, 0x00, 0x0a, '8', '.', '0',
    };
    assert(probe_with_banner(unterminated_pkt, sizeof(unterminated_pkt)) == CWIST_RDBMS_NONE);

    printf("PASS: MySQL/MariaDB HandshakeV10 classification\n");
}

int main(void) {
    test_interrupted_probe();
    test_postgres_fallback_on_port_1433();
    test_mysql_handshake_classification();
    test_null_app();
    test_unbound_port();
    test_probe_unbound_port();
    test_double_mount();
    test_invalid_inputs();
    test_public_api_declaration();
    printf("All RDBMS auto-mount tests passed.\n");
    return 0;
}
