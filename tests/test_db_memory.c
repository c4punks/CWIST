#define _POSIX_C_SOURCE 200809L
/* cwist_db_open_memory / cwist_db_serialize: blob-backed databases. */
#include <cwist/core/db/sql.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cjson/cJSON.h>
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

static void assert_names(cwist_db *db, const char *expected_csv) {
    cJSON *result = NULL;
    cwist_error_t err = cwist_db_query(db, "SELECT name FROM t ORDER BY id;", &result);
    assert(err.error.err_i16 == 0);
    assert(result != NULL && cJSON_IsArray(result));
    size_t cap = strlen(expected_csv) + 1;
    char *csv = (char *)cwist_alloc(cap);
    assert(csv != NULL);
    csv[0] = '\0';
    cJSON *row;
    cJSON_ArrayForEach(row, result) {
        cJSON *name = cJSON_GetObjectItem(row, "name");
        assert(name != NULL && cJSON_IsString(name));
        if (csv[0]) strncat(csv, ",", cap - strlen(csv) - 1);
        strncat(csv, name->valuestring, cap - strlen(csv) - 1);
    }
    assert(strcmp(csv, expected_csv) == 0);
    cwist_free(csv);
    cJSON_Delete(result);
}

typedef struct {
    void *blob;
    size_t blob_len;
} db_serialize_thread_arg;

static void *serialize_db_worker(void *raw) {
    db_serialize_thread_arg *arg = (db_serialize_thread_arg *)raw;
    cwist_db *src = NULL;
    assert(cwist_db_open(&src, ":memory:").error.err_i16 == 0);
    assert(
        cwist_db_exec(src, "CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT);").error.err_i16 ==
        0);
    assert(cwist_db_exec(src, "INSERT INTO t (name) VALUES ('worker');").error.err_i16 == 0);

    size_t before = cwist_gc_scope_pending_count();
    assert(cwist_db_serialize(src, &arg->blob, &arg->blob_len).error.err_i16 == 0);
    assert(arg->blob != NULL && arg->blob_len > 0);
    assert(cwist_gc_scope_pending_count() == before);

    cwist_db_close(src);
    return NULL;
}

static void test_db_serialize_full_gc_disown(void) {
    /* Enables global full-GC mode for the rest of this process; must run last. */
    cwist_full_gc(true);
    assert(cwist_full_gc_enabled());

    cwist_db *src = NULL;
    assert(cwist_db_open(&src, ":memory:").error.err_i16 == 0);
    assert(
        cwist_db_exec(src, "CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT);").error.err_i16 ==
        0);
    assert(cwist_db_exec(src, "INSERT INTO t (name) VALUES ('alpha'), ('beta');").error.err_i16 ==
           0);

    size_t pending_before = cwist_gc_scope_pending_count();
    void *blob = NULL;
    size_t blob_len = 0;
    assert(cwist_db_serialize(src, &blob, &blob_len).error.err_i16 == 0);
    assert(blob != NULL && blob_len > 0);
    assert(cwist_gc_scope_pending_count() == pending_before);
    cwist_db_close(src);

    /* Explicit scope flush must not reap the caller-owned image. */
    cwist_gc_scope_flush(); /* cwist-ack: cwist_gc_scope_flush */
    cwist_db *dst = NULL;
    assert(cwist_db_open_memory(&dst, blob, blob_len, 1).error.err_i16 == 0);
    assert_names(dst, "alpha,beta");
    cwist_db_close(dst);
    cwist_free(blob);

    /* Cross-thread handoff: worker exits cleanly before main consumes the image. */
    db_serialize_thread_arg arg = {.blob = NULL, .blob_len = 0};
    pthread_t worker;
    assert(pthread_create(&worker, NULL, serialize_db_worker, &arg) == 0);
    assert(pthread_join(worker, NULL) == 0);

    cwist_db *cross = NULL;
    assert(cwist_db_open_memory(&cross, arg.blob, arg.blob_len, 1).error.err_i16 == 0);
    assert_names(cross, "worker");
    cwist_db_close(cross);
    cwist_free(arg.blob);
    /* cwist_full_gc(true) latches process-wide; this test runs last. */
}

int main(void) {
    /* Build a source image in a scratch in-memory db. */
    cwist_db *src = NULL;
    assert(cwist_db_open(&src, ":memory:").error.err_i16 == 0);
    assert(
        cwist_db_exec(src, "CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT);").error.err_i16 ==
        0);
    assert(cwist_db_exec(src, "INSERT INTO t (name) VALUES ('alpha'), ('beta');").error.err_i16 ==
           0);

    void *blob = NULL;
    size_t blob_len = 0;
    assert(cwist_db_serialize(src, &blob, &blob_len).error.err_i16 == 0);
    assert(blob != NULL && blob_len > 0);
    assert(memcmp(blob, "SQLite format 3\0", 16) == 0);
    cwist_db_close(src);

    /* Read-only open: queries work, writes are rejected. */
    cwist_db *ro = NULL;
    assert(cwist_db_open_memory(&ro, blob, (size_t)blob_len, 1).error.err_i16 == 0);
    assert_names(ro, "alpha,beta");
    cwist_error_t we = cwist_db_exec(ro, "INSERT INTO t (name) VALUES ('nope');");
    assert(!cwist_error_is_ok(&we));
    cwist_error_dispose(&we);
    cwist_db_close(ro);

    /* Read-write open: the caller's buffer is untouched by writes. */
    cwist_db *rw = NULL;
    assert(cwist_db_open_memory(&rw, blob, (size_t)blob_len, 0).error.err_i16 == 0);
    assert(cwist_db_exec(rw, "INSERT INTO t (name) VALUES ('gamma');").error.err_i16 == 0);
    assert_names(rw, "alpha,beta,gamma");

    /* Serialize round-trip: the write survives into a new in-memory db. */
    void *blob2 = NULL;
    size_t blob2_len = 0;
    assert(cwist_db_serialize(rw, &blob2, &blob2_len).error.err_i16 == 0);
    cwist_db_close(rw);

    cwist_db *rw2 = NULL;
    assert(cwist_db_open_memory(&rw2, blob2, blob2_len, 0).error.err_i16 == 0);
    assert_names(rw2, "alpha,beta,gamma");
    cwist_db_close(rw2);

    /* Original blob was copied on open: still byte-identical and reusable. */
    cwist_db *again = NULL;
    assert(cwist_db_open_memory(&again, blob, (size_t)blob_len, 0).error.err_i16 == 0);
    assert_names(again, "alpha,beta");
    cwist_db_close(again);

    /* Bad input rejected. */
    cwist_db *bad = NULL;
    assert(cwist_db_open_memory(&bad, NULL, 10, 0).error.err_i16 != 0);
    assert(bad == NULL);
    assert(cwist_db_open_memory(&bad, blob, 0, 0).error.err_i16 != 0);
    assert(bad == NULL);

    cwist_free(blob);
    cwist_free(blob2);
    test_db_serialize_full_gc_disown();
    printf("test_db_memory: OK\n");
    return 0;
}
