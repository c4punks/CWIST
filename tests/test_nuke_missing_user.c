#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <cwist/sys/app/app.h>
#include <cwist/core/db/nuke_db.h>
#include <cwist/core/db/sql.h>
#include <cjson/cJSON.h>
#include <signal.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static char g_tmpdir[64];
static char g_db_path[80];
static int g_tmpdir_created;

static void cleanup_tmpdir(void) {
    if (g_db_path[0]) {
        char aux[96];
        unlink(g_db_path);
        snprintf(aux, sizeof(aux), "%s-wal", g_db_path);
        unlink(aux);
        snprintf(aux, sizeof(aux), "%s-shm", g_db_path);
        unlink(aux);
        g_db_path[0] = '\0';
    }
    if (g_tmpdir_created) {
        rmdir(g_tmpdir);
        g_tmpdir_created = 0;
    }
}

static void test_missing_user_lookup(cwist_db *db) {
    cJSON *result = NULL;
    cwist_error_t err = cwist_db_query(db, "SELECT username FROM users WHERE id = -1;", &result);
    assert(err.error.err_i16 == 0);
    assert(result != NULL);
    assert(cJSON_GetArraySize(result) == 0);
    cJSON_Delete(result);
}

static void test_missing_table_query(cwist_db *db) {
    cJSON *result = NULL;
    cwist_error_t err = cwist_db_query(db, "SELECT * FROM __cwist_missing_table;", &result);
    assert(err.errtype == CWIST_ERR_JSON);
    assert(result == NULL);
    cwist_error_dispose(&err);
}

static void test_null_db_guards(void) {
    cJSON *result = NULL;
    cwist_error_t query_err = cwist_db_query(NULL, "SELECT 1;", &result);
    assert(query_err.error.err_i16 == -1);
    assert(result == NULL);

    cwist_error_t exec_err = cwist_db_exec(NULL, "CREATE TABLE x(id INT);");
    assert(exec_err.error.err_i16 == -1);
}

static void test_integrity_check(cwist_db *db) {
    cJSON *result = NULL;
    cwist_error_t err = cwist_db_query(db, "PRAGMA integrity_check;", &result);
    assert(err.error.err_i16 == 0);
    assert(result != NULL);
    assert(cJSON_GetArraySize(result) == 1);
    cJSON *row = cJSON_GetArrayItem(result, 0);
    assert(row != NULL);
    cJSON *val = cJSON_GetObjectItem(row, "integrity_check");
    assert(val && val->valuestring);
    assert(strcmp(val->valuestring, "ok") == 0);
    cJSON_Delete(result);
}

int main(void) {
    snprintf(g_tmpdir, sizeof(g_tmpdir), "/tmp/cwist_nuke_test.XXXXXX");
    if (!mkdtemp(g_tmpdir)) {
        perror("mkdtemp");
        return 1;
    }
    g_tmpdir_created = 1;
    snprintf(g_db_path, sizeof(g_db_path), "%s/nuke_test.db", g_tmpdir);
    atexit(cleanup_tmpdir);
    const char *db_path = g_db_path;

    sqlite3 *setup = NULL;
    if (sqlite3_open(db_path, &setup) == SQLITE_OK) {
        sqlite3_exec(setup, "CREATE TABLE IF NOT EXISTS users(id INT, username TEXT);", NULL, NULL,
                     NULL);
        sqlite3_close(setup);
    } else {
        fprintf(stderr, "Failed to create test DB\n");
        return 1;
    }

    sigset_t mask_before, mask_after;
    sigemptyset(&mask_before);
    assert(pthread_sigmask(SIG_SETMASK, NULL, &mask_before) == 0);
    bool term_was_blocked = sigismember(&mask_before, SIGTERM) == 1;

    if (cwist_nuke_init(db_path, 0) != 0) {
        fprintf(stderr, "cwist_nuke_init failed\n");
        unlink(db_path);
        return 1;
    }

    sqlite3 *handle = cwist_nuke_get_db();
    if (!handle) {
        fprintf(stderr, "cwist_nuke_get_db returned NULL\n");
        cwist_nuke_close();
        unlink(db_path);
        return 1;
    }

    cwist_db db = {0};
    db.conn = handle;

    test_missing_user_lookup(&db);
    test_missing_table_query(&db);
    test_integrity_check(&db);
    test_null_db_guards();

    /* #1733: deserialize must free data with sqlite3_free even when data_len <= 0. */
    unsigned char *dummy0 = sqlite3_malloc(16);
    assert(dummy0 != NULL);
    assert(cwist_nuke_deserialize(dummy0, 0) == -1);
    unsigned char *dummy_neg = sqlite3_malloc(16);
    assert(dummy_neg != NULL);
    assert(cwist_nuke_deserialize(dummy_neg, -5) == -1);

    assert(sqlite3_exec(handle, "CREATE TABLE IF NOT EXISTS stable_state(id INT);", NULL, NULL,
                        NULL) == SQLITE_OK);
    assert(cwist_nuke_force_disk_mode() == 0);
    assert(cwist_nuke_get_db() == handle);
    assert(sqlite3_exec(handle, "INSERT INTO stable_state VALUES (1);", NULL, NULL, NULL) ==
           SQLITE_OK);
    assert(sqlite3_exec(handle, "INSERT INTO stable_state VALUES (2);", NULL, NULL, NULL) ==
           SQLITE_OK);

    /* Serialize still works cleanly after mem_db has been closed in disk mode. */
    sqlite3_int64 ser_len = 0;
    unsigned char *ser = cwist_nuke_serialize(&ser_len);
    assert(ser != NULL && ser_len > 0);
    sqlite3_free(ser);

    printf("[NukeDB] Missing-record safety tests passed.\n");

    cwist_nuke_close();

    /* #1733: signal mask must be restored on close. */
    sigemptyset(&mask_after);
    assert(pthread_sigmask(SIG_SETMASK, NULL, &mask_after) == 0);
    assert((sigismember(&mask_after, SIGTERM) == 1) == term_was_blocked);

    /* #1916 & #1930: NukeDB must NOT block SIGINT/SIGTERM, must wake promptly
     * on close even with a long sync_interval_ms, must be fork-safe (child sees
     * unblocked SIGTERM, detached handles, and safe atexit/SIGTERM exit), and
     * must use sqlite3_close_v2() when statements outlive close. */
    assert(cwist_nuke_init(db_path, 60000) == 0);
    sigset_t mask_live;
    sigemptyset(&mask_live);
    assert(pthread_sigmask(SIG_SETMASK, NULL, &mask_live) == 0);
    assert((sigismember(&mask_live, SIGTERM) == 1) == term_was_blocked);
    assert(sigismember(&mask_live, SIGINT) == 0);

    /* Fork test 1: child exits cleanly via exit(0) (atexit(cwist_nuke_close) safe). */
    pid_t pid_exit = fork();
    assert(pid_exit >= 0);
    if (pid_exit == 0) {
        /* Disarm parent's tmpdir cleanup atexit handler in the child while still
         * exercising atexit(cwist_nuke_close). */
        g_db_path[0] = '\0';
        g_tmpdir_created = 0;
        sigset_t child_mask;
        sigemptyset(&child_mask);
        if (pthread_sigmask(SIG_SETMASK, NULL, &child_mask) != 0) _exit(10);
        if (sigismember(&child_mask, SIGTERM) != 0) _exit(11);
        if (cwist_nuke_get_db() != NULL) _exit(12);
        exit(0);
    }
    int status = 0;
    assert(waitpid(pid_exit, &status, 0) == pid_exit);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* Fork test 2: child receives SIGTERM promptly instead of deadlocking. */
    pid_t pid_term = fork();
    assert(pid_term >= 0);
    if (pid_term == 0) {
        for (;;) pause();
    }
    assert(kill(pid_term, SIGTERM) == 0);
    status = 0;
    assert(waitpid(pid_term, &status, 0) == pid_term);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);

    /* Parent handle stays healthy and close finishes well below 60s interval. */
    handle = cwist_nuke_get_db();
    assert(handle != NULL);
    sqlite3_stmt *active_stmt = NULL;
    assert(sqlite3_prepare_v2(handle, "SELECT count(*) FROM stable_state;", -1, &active_stmt,
                              NULL) == SQLITE_OK);
    assert(sqlite3_step(active_stmt) == SQLITE_ROW);

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    cwist_nuke_close();
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long close_ms = (t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L;
    assert(close_ms < 2000);
    /* Finalizing after close releases the sqlite3_close_v2 zombie cleanly. */
    assert(sqlite3_finalize(active_stmt) == SQLITE_OK);

    /* Verify normal-mode close also checkpoints WAL frames to the main DB file. */
    assert(cwist_nuke_init(db_path, 0) == 0);
    handle = cwist_nuke_get_db();
    assert(handle != NULL);
    assert(sqlite3_exec(handle, "INSERT INTO stable_state VALUES (3);", NULL, NULL, NULL) ==
           SQLITE_OK);
    cwist_nuke_close();

    char wal_path[96];
    snprintf(wal_path, sizeof(wal_path), "%s-wal", db_path);
    struct stat wal_st;
    assert(stat(wal_path, &wal_st) != 0 || wal_st.st_size == 0);

    setup = NULL;
    assert(sqlite3_open(db_path, &setup) == SQLITE_OK);
    sqlite3_stmt *stmt = NULL;
    assert(sqlite3_prepare_v2(setup, "SELECT count(*) FROM stable_state;", -1, &stmt, NULL) ==
           SQLITE_OK);
    assert(sqlite3_step(stmt) == SQLITE_ROW);
    assert(sqlite3_column_int(stmt, 0) == 3);
    sqlite3_finalize(stmt);
    sqlite3_close(setup);

    /* #1929: cwist_app_use_db() replacing an active NukeDB handle must close
     * NukeDB and free the libttak wrapper rather than calling cwist_db_close(). */
    {
        char fallback_db[96];
        snprintf(fallback_db, sizeof(fallback_db), "%s/plain.db", g_tmpdir);
        cwist_app *app = cwist_app_create();
        assert(app != NULL);
        cwist_error_t nerr = cwist_app_use_nuke_db(app, db_path, 50);
        assert(nerr.error.err_i16 == 0);
        assert(app->nuke_enabled == true);

        cwist_error_t derr = cwist_app_use_db(app, fallback_db);
        assert(derr.error.err_i16 == 0);
        assert(app->nuke_enabled == false);
        cwist_db *plain = cwist_app_get_db(app);
        assert(plain != NULL);
        cwist_error_t eerr = cwist_db_exec(plain, "CREATE TABLE ok(x INT); INSERT INTO ok VALUES(42);");
        assert(eerr.error.err_i16 == 0);
        cJSON *rows = NULL;
        cwist_error_t qerr = cwist_db_query(plain, "SELECT x FROM ok;", &rows);
        assert(qerr.error.err_i16 == 0 && rows != NULL && cJSON_GetArraySize(rows) == 1);
        cJSON_Delete(rows);

        cwist_app_destroy(app);
        unlink(fallback_db);
    }

    unlink(db_path);
    return 0;
}
