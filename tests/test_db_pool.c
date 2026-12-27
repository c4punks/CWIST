#define _POSIX_C_SOURCE 200809L
#include <cwist/core/db/pool.h>
#include <cwist/core/mem/gc.h>
#include <cjson/cJSON.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <sys/wait.h>
#include <unistd.h>

enum { POOL_TEST_WAITERS = 8 };

typedef struct {
    cwist_db_pool_t *pool;
    atomic_int started;
} pool_waiter_ctx;

static void *blocked_acquire(void *arg) {
    pool_waiter_ctx *ctx = arg;
    atomic_fetch_add_explicit(&ctx->started, 1, memory_order_release);
    return cwist_db_pool_acquire(ctx->pool);
}

typedef struct {
    cwist_db_pool_t *pool;
    bool done;
} pool_destroy_ctx;

static void *destroy_pool(void *arg) {
    pool_destroy_ctx *ctx = arg;
    ctx->done = cwist_db_pool_destroy_timeout(ctx->pool, 10000);
    return NULL;
}

/* Waiters blocked on an empty pool are released by the destroy, which then
 * waits for the leased connection. The connection is returned only after
 * every waiter has left with NULL: returned earlier, it would wake a waiter
 * that takes it before the destroy marks the pool closing, and that lease
 * would never come back (the test used to race the two under ASan). */
static void test_destroy_with_waiters(void) {
    cwist_db_pool_t *pool = cwist_db_pool_create(":memory:", 1);
    assert(pool != NULL);
    cwist_db *held = cwist_db_pool_acquire(pool);
    assert(held != NULL);

    pool_waiter_ctx ctx = {.pool = pool};
    atomic_init(&ctx.started, 0);
    pthread_t threads[POOL_TEST_WAITERS];
    for (int i = 0; i < POOL_TEST_WAITERS; i++)
        assert(pthread_create(&threads[i], NULL, blocked_acquire, &ctx) == 0);
    while (atomic_load_explicit(&ctx.started, memory_order_acquire) != POOL_TEST_WAITERS) {
        struct timespec yield = {.tv_nsec = 1000000L};
        nanosleep(&yield, NULL);
    }
    struct timespec pause = {.tv_nsec = 50000000L};
    nanosleep(&pause, NULL);

    pool_destroy_ctx dctx = {.pool = pool, .done = false};
    pthread_t destroyer;
    assert(pthread_create(&destroyer, NULL, destroy_pool, &dctx) == 0);
    for (int i = 0; i < POOL_TEST_WAITERS; i++) {
        void *result = (void *)1;
        assert(pthread_join(threads[i], &result) == 0);
        assert(result == NULL);
    }
    cwist_db_pool_release(pool, held);
    assert(pthread_join(destroyer, NULL) == 0);
    assert(dctx.done);
}

static void test_pool_full_gc_disown(void) {
    cwist_full_gc(true);
    size_t before = cwist_gc_scope_pending_count();
    cwist_db_pool_t *pool = cwist_db_pool_create(":memory:", 2);
    assert(pool != NULL);
    assert(cwist_gc_scope_pending_count() == before);
    cwist_gc_scope_flush();
    cwist_error_t err = cwist_db_pool_exec(pool, "CREATE TABLE gc_t (id INTEGER PRIMARY KEY);");
    assert(cwist_error_is_ok(&err));
    cwist_db_pool_destroy(pool);
    cwist_full_gc(false);
}

static void test_pool_release_rolls_back_uncommitted_tx(void) {
    cwist_db_pool_t *pool = cwist_db_pool_create(":memory:", 1);
    assert(pool != NULL);
    cwist_error_t err = cwist_db_pool_exec(pool, "CREATE TABLE tx_t (id INTEGER PRIMARY KEY);");
    assert(cwist_error_is_ok(&err));

    /* Borrower opens a transaction and releases without COMMIT/ROLLBACK. */
    cwist_db *c1 = cwist_db_pool_acquire(pool);
    assert(c1 != NULL);
    err = cwist_db_exec(c1, "BEGIN; INSERT INTO tx_t VALUES (42);");
    assert(cwist_error_is_ok(&err));
    assert(sqlite3_get_autocommit(c1->conn) == 0);
    cwist_db_pool_release(pool, c1);

    /* Next borrower gets the same handle back in clean autocommit state. */
    cwist_db *c2 = cwist_db_pool_acquire(pool);
    assert(c2 == c1);
    assert(sqlite3_get_autocommit(c2->conn) != 0);

    cJSON *rows = NULL;
    err = cwist_db_query(c2, "SELECT count(*) AS n FROM tx_t;", &rows);
    assert(cwist_error_is_ok(&err));
    assert(strcmp(cJSON_GetObjectItem(cJSON_GetArrayItem(rows, 0), "n")->valuestring, "0") == 0);
    cJSON_Delete(rows);

    /* A fresh transaction on the reused handle succeeds. */
    err = cwist_db_exec(c2, "BEGIN; INSERT INTO tx_t VALUES (7); COMMIT;");
    assert(cwist_error_is_ok(&err));
    cwist_db_pool_release(pool, c2);

    cwist_db_pool_destroy(pool);
}

static int deny_rollback_authorizer(void *ctx, int action, const char *arg1, const char *arg2,
                                    const char *db_name, const char *trigger) {
    (void)ctx;
    (void)arg2;
    (void)db_name;
    (void)trigger;
    if (action == SQLITE_TRANSACTION && arg1 && strcmp(arg1, "ROLLBACK") == 0) {
        return SQLITE_DENY;
    }
    return SQLITE_OK;
}

typedef struct {
    cwist_db_pool_t *pool;
    cwist_db *conn;
    atomic_int go;
} double_release_ctx;

static void *double_release_worker(void *arg) {
    double_release_ctx *ctx = (double_release_ctx *)arg;
    while (!atomic_load_explicit(&ctx->go, memory_order_acquire)) {
    }
    cwist_db_pool_release(ctx->pool, ctx->conn);
    return NULL;
}

static void test_pool_release_failed_rollback_and_double_release(void) {
    /* #1924: when ROLLBACK fails on release, pool must replace the dirty
     * handle rather than returning an in-transaction connection to idle_slots. */
    cwist_db_pool_t *pool = cwist_db_pool_create(":memory:", 1);
    assert(pool != NULL);
    cwist_error_t err = cwist_db_pool_exec(pool, "CREATE TABLE rb_fail (id INTEGER PRIMARY KEY);");
    assert(cwist_error_is_ok(&err));

    cwist_db *c1 = cwist_db_pool_acquire(pool);
    assert(c1 != NULL);
    err = cwist_db_exec(c1, "BEGIN; INSERT INTO rb_fail VALUES (99);");
    assert(cwist_error_is_ok(&err));
    assert(sqlite3_get_autocommit(c1->conn) == 0);
    assert(sqlite3_set_authorizer(c1->conn, deny_rollback_authorizer, NULL) == SQLITE_OK);

    /* Concurrent double-release while rollback fails must not race or corrupt in_use. */
    double_release_ctx dctx = {.pool = pool, .conn = c1};
    atomic_init(&dctx.go, 0);
    pthread_t t1, t2;
    assert(pthread_create(&t1, NULL, double_release_worker, &dctx) == 0);
    assert(pthread_create(&t2, NULL, double_release_worker, &dctx) == 0);
    atomic_store_explicit(&dctx.go, 1, memory_order_release);
    assert(pthread_join(t1, NULL) == 0);
    assert(pthread_join(t2, NULL) == 0);
    assert(cwist_db_pool_in_use(pool) == 0);

    cwist_db *c2 = cwist_db_pool_acquire(pool);
    assert(c2 != NULL);
    assert(sqlite3_get_autocommit(c2->conn) != 0);
    cJSON *rows = NULL;
    err = cwist_db_query(c2, "SELECT count(*) AS n FROM rb_fail;", &rows);
    assert(cwist_error_is_ok(&err) && rows != NULL);
    assert(strcmp(cJSON_GetObjectItem(cJSON_GetArrayItem(rows, 0), "n")->valuestring, "0") == 0);
    cJSON_Delete(rows);
    cwist_db_pool_release(pool, c2);
    cwist_db_pool_destroy(pool);
}

static void test_sqlite_parameterized_queries(void) {
    /* Direct cwist_db parameterized exec & query */
    cwist_db *db = NULL;
    cwist_error_t err = cwist_db_open(&db, ":memory:");
    assert(cwist_error_is_ok(&err) && db != NULL);

    err = cwist_db_exec_params(db,
                               "CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT, note TEXT);",
                               0, NULL);
    assert(cwist_error_is_ok(&err));

    const char *injection = "alice'; DROP TABLE items; --";
    const char *insert1[] = {injection, NULL};
    err = cwist_db_exec_params(db, "INSERT INTO items (name, note) VALUES (?, ?);", 2, insert1);
    assert(cwist_error_is_ok(&err));

    const char *insert2[] = {"bob", "hello"};
    err = cwist_db_exec_params(db, "INSERT INTO items (name, note) VALUES (?, ?);", 2, insert2);
    assert(cwist_error_is_ok(&err));

    /* Query for injection payload literally; table must remain intact and NULL must stay JSON null */
    cJSON *rows = NULL;
    const char *q1[] = {injection};
    err = cwist_db_query_params(db, "SELECT name, note FROM items WHERE name = ?;", 1, q1, &rows);
    assert(cwist_error_is_ok(&err) && rows != NULL);
    assert(cJSON_GetArraySize(rows) == 1);
    cJSON *r0 = cJSON_GetArrayItem(rows, 0);
    assert(strcmp(cJSON_GetObjectItem(r0, "name")->valuestring, injection) == 0);
    assert(cJSON_IsNull(cJSON_GetObjectItem(r0, "note")));
    cJSON_Delete(rows);

    /* NULL parameter binding */
    const char *q_null[] = {NULL};
    err = cwist_db_query_params(db, "SELECT (? IS NULL) AS is_null;", 1, q_null, &rows);
    assert(cwist_error_is_ok(&err) && rows != NULL);
    assert(cJSON_GetArraySize(rows) == 1);
    assert(strcmp(cJSON_GetObjectItem(cJSON_GetArrayItem(rows, 0), "is_null")->valuestring, "1") == 0);
    cJSON_Delete(rows);

    /* Parameter count mismatch, multi-statement rejection, and invalid arguments */
    err = cwist_db_exec_params(db, "INSERT INTO items (name, note) VALUES (?, ?);", 1, q1);
    assert(!cwist_error_is_ok(&err));
    err = cwist_db_exec_params(db, "INSERT INTO items (name) VALUES (?); DROP TABLE items;", 1, q1);
    assert(!cwist_error_is_ok(&err));
    err = cwist_db_exec_params(NULL, "SELECT 1;", 0, NULL);
    assert(!cwist_error_is_ok(&err));
    err = cwist_db_exec_params(db, "SELECT ?;", -1, NULL);
    assert(!cwist_error_is_ok(&err));
    err = cwist_db_exec_params(db, "SELECT ?;", 1, NULL);
    assert(!cwist_error_is_ok(&err));

    rows = (cJSON *)1;
    err = cwist_db_query_params(db, "SELECT * FROM items WHERE name = ?;", 0, NULL, &rows);
    assert(!cwist_error_is_ok(&err) && rows == NULL);
    err = cwist_db_query_params(NULL, "SELECT 1;", 0, NULL, &rows);
    assert(!cwist_error_is_ok(&err) && rows == NULL);
    err = cwist_db_query_params(db, "SELECT 1;", 0, NULL, NULL);
    assert(!cwist_error_is_ok(&err));

    cwist_db_close(db);

    /* Pooled parameterized exec & query */
    cwist_db_pool_t *pool = cwist_db_pool_create(":memory:", 2);
    assert(pool != NULL);
    err = cwist_db_pool_exec_params(
        pool, "CREATE TABLE pitems (id INTEGER PRIMARY KEY, name TEXT, note TEXT);", 0, NULL);
    assert(cwist_error_is_ok(&err));

    const char *p1[] = {injection, NULL};
    err = cwist_db_pool_exec_params(pool, "INSERT INTO pitems (name, note) VALUES (?, ?);", 2, p1);
    assert(cwist_error_is_ok(&err));
    const char *p2[] = {"carol", "pooled"};
    err = cwist_db_pool_exec_params(pool, "INSERT INTO pitems (name, note) VALUES (?, ?);", 2, p2);
    assert(cwist_error_is_ok(&err));

    rows = NULL;
    const char *pq[] = {"carol"};
    err = cwist_db_pool_query_params(pool, "SELECT name, note FROM pitems WHERE name = ?;", 1, pq,
                                     &rows);
    assert(cwist_error_is_ok(&err) && rows != NULL);
    assert(cJSON_GetArraySize(rows) == 1);
    assert(strcmp(cJSON_GetObjectItem(cJSON_GetArrayItem(rows, 0), "note")->valuestring,
                  "pooled") == 0);
    cJSON_Delete(rows);

    /* Verify injection row also exists untouched with NULL note */
    rows = NULL;
    err = cwist_db_pool_query_params(pool, "SELECT name, note FROM pitems WHERE name = ?;", 1, q1,
                                     &rows);
    assert(cwist_error_is_ok(&err) && rows != NULL);
    assert(cJSON_GetArraySize(rows) == 1);
    assert(cJSON_IsNull(cJSON_GetObjectItem(cJSON_GetArrayItem(rows, 0), "note")));
    cJSON_Delete(rows);

    /* Error cases must not leak pool leases */
    err = cwist_db_pool_exec_params(NULL, "SELECT 1;", 0, NULL);
    assert(!cwist_error_is_ok(&err));
    rows = (cJSON *)1;
    err = cwist_db_pool_query_params(NULL, "SELECT 1;", 0, NULL, &rows);
    assert(!cwist_error_is_ok(&err) && rows == NULL);
    err = cwist_db_pool_exec_params(pool, "INSERT INTO pitems (name) VALUES (?);", 0, NULL);
    assert(!cwist_error_is_ok(&err));
    assert(cwist_db_pool_in_use(pool) == 0);

    cwist_db_pool_destroy(pool);
}

static void test_pool_fork_guard(void) {
    cwist_db_pool_t *pool = cwist_db_pool_create(":memory:", 2);
    assert(pool != NULL);
    cwist_error_t err = cwist_db_pool_exec(pool, "CREATE TABLE fg_t (id INTEGER PRIMARY KEY);");
    assert(cwist_error_is_ok(&err));
    err = cwist_db_pool_exec(pool, "INSERT INTO fg_t VALUES (1);");
    assert(cwist_error_is_ok(&err));

    cwist_db *held = cwist_db_pool_acquire(pool);
    assert(held != NULL);
    assert(cwist_db_pool_in_use(pool) == 1);

    fflush(NULL);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int ok = 1;
        if (cwist_db_pool_in_use(pool) != 0) ok = 0;
        if (cwist_db_pool_acquire(pool) != NULL) ok = 0;
        if (cwist_db_pool_acquire_timeout(pool, 50) != NULL) ok = 0;

        cwist_error_t cerr = cwist_db_pool_exec(pool, "INSERT INTO fg_t VALUES (2);");
        if (cwist_error_is_ok(&cerr)) ok = 0;

        cJSON *rows = NULL;
        cerr = cwist_db_pool_query(pool, "SELECT * FROM fg_t;", &rows);
        if (cwist_error_is_ok(&cerr)) ok = 0;

        const char *params[] = {"3"};
        cerr = cwist_db_pool_exec_params(pool, "INSERT INTO fg_t VALUES (?);", 1, params);
        if (cwist_error_is_ok(&cerr)) ok = 0;

        rows = (cJSON *)1;
        cerr = cwist_db_pool_query_params(pool, "SELECT * FROM fg_t;", 0, NULL, &rows);
        if (cwist_error_is_ok(&cerr) || rows != NULL) ok = 0;

        cwist_db_pool_release(pool, held);
        if (cwist_db_pool_destroy_timeout(pool, 50)) ok = 0;
        cwist_db_pool_destroy(pool);
        _exit(ok ? 0 : 1);
    }

    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* Parent pool state and data must be completely untouched. */
    assert(cwist_db_pool_in_use(pool) == 1);
    cwist_db_pool_release(pool, held);
    assert(cwist_db_pool_in_use(pool) == 0);

    cJSON *rows = NULL;
    err = cwist_db_pool_query(pool, "SELECT count(*) AS n FROM fg_t;", &rows);
    assert(cwist_error_is_ok(&err) && rows != NULL);
    assert(strcmp(cJSON_GetObjectItem(cJSON_GetArrayItem(rows, 0), "n")->valuestring, "1") == 0);
    cJSON_Delete(rows);
    cwist_db_pool_destroy(pool);
}

static void test_pool_fifo_rotation(void) {
    /* #1999: idle_slots must rotate FIFO so a failed-reconnect slot pushed back
     * goes to the tail instead of starving healthy slots underneath. */
    cwist_db_pool_t *pool = cwist_db_pool_create(":memory:", 2);
    assert(pool != NULL);

    cwist_db *a = cwist_db_pool_acquire(pool);
    cwist_db *b = cwist_db_pool_acquire(pool);
    assert(a != NULL && b != NULL && a != b);

    cwist_db_pool_release(pool, a);
    cwist_db_pool_release(pool, b);

    cwist_db *c = cwist_db_pool_acquire(pool);
    cwist_db *d = cwist_db_pool_acquire(pool);
    assert(c == a && d == b);

    cwist_db_pool_release(pool, c);
    cwist_db_pool_release(pool, d);
    cwist_db_pool_destroy(pool);
}

int main(void) {
    /* Run the fork()-based owner_pid guard test before spawning any threads so TSan stays clean. */
    test_pool_fork_guard();

    /* An unopenable path must fail cleanly instead of crashing. */
    assert(cwist_db_pool_create("/cwist-no-such-dir/pool.db", 4) == NULL);

    cwist_db_pool_t *pool = cwist_db_pool_create(":memory:", 3);
    assert(pool != NULL);

    cwist_error_t err =
        cwist_db_pool_exec(pool, "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT);");
    assert(cwist_error_is_ok(&err));

    err = cwist_db_pool_exec(pool, "INSERT INTO users (name) VALUES ('alice'), ('bob');");
    assert(cwist_error_is_ok(&err));

    cJSON *result = NULL;
    err = cwist_db_pool_query(pool, "SELECT * FROM users ORDER BY id;", &result);
    assert(cwist_error_is_ok(&err));
    assert(result != NULL);
    assert(cJSON_IsArray(result));
    assert(cJSON_GetArraySize(result) == 2);

    cJSON *first = cJSON_GetArrayItem(result, 0);
    cJSON *name = cJSON_GetObjectItem(first, "name");
    assert(name != NULL && cJSON_IsString(name));
    assert(strcmp(name->valuestring, "alice") == 0);

    cJSON_Delete(result);

    /* Manual acquire/release smoke test. */
    cwist_db *conn = cwist_db_pool_acquire(pool);
    assert(conn != NULL);
    cwist_db_pool_release(pool, conn);

    /* A stale release must be a no-op. */
    cwist_db_pool_release(pool, conn);
    assert(cwist_db_pool_in_use(pool) == 0);

    /* Every connection shares the :memory: database and timeout is bounded. */
    conn = cwist_db_pool_acquire(pool);
    assert(conn != NULL);
    assert(cwist_db_pool_in_use(pool) == 1);
    cwist_db_pool_release(pool, conn);

    cwist_db *one = cwist_db_pool_acquire(pool);
    cwist_db *two = cwist_db_pool_acquire(pool);
    cwist_db *three = cwist_db_pool_acquire(pool);
    assert(one && two && three);
    assert(cwist_db_pool_in_use(pool) == 3);
    assert(cwist_db_pool_acquire_timeout(pool, 5) == NULL);
    cwist_db_pool_release(pool, one);
    cwist_db_pool_release(pool, two);
    cwist_db_pool_release(pool, three);

    /* An orphaned lease must not make shutdown wait forever.  Timed shutdown
     * closes the pool to new borrowers, preserves the leased handle, and can
     * complete safely after its owner returns it. */
    conn = cwist_db_pool_acquire(pool);
    assert(conn != NULL);
    struct timespec started, finished;
    clock_gettime(CLOCK_MONOTONIC, &started);
    assert(!cwist_db_pool_destroy_timeout(pool, 5));
    clock_gettime(CLOCK_MONOTONIC, &finished);
    long elapsed_ms = (finished.tv_sec - started.tv_sec) * 1000L +
                      (finished.tv_nsec - started.tv_nsec) / 1000000L;
    assert(elapsed_ms < 500);
    assert(cwist_db_pool_acquire_timeout(pool, 1) == NULL);
    cwist_db_pool_release(pool, conn);
    assert(cwist_db_pool_destroy_timeout(pool, 100));
    test_destroy_with_waiters();
    test_pool_full_gc_disown();
    test_pool_release_rolls_back_uncommitted_tx();
    test_pool_release_failed_rollback_and_double_release();
    test_pool_fifo_rotation();
    test_sqlite_parameterized_queries();
    printf("All DB pool tests passed.\n");
    return 0;
}
