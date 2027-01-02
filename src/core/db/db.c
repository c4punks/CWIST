#include <cwist/core/db/sql.h>
#include <cwist/core/utils/json_heal.h>
#include <cwist/core/utils/zod.h>
#include <cwist/sys/err/cwist_err.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdbool.h>
#include "../utils/number_internal.h"
#include "../utils/json_internal.h"
#include "../utils/zod_internal.h"

/**
 * @file db.c
 * @brief SQLite convenience wrappers for query execution and JSON healing.
 */

/* Busy timeout set on every connection cwist_db_open() creates, matching
 * cwist_db_pool_create(). Statements
 * never change it (#962); call sqlite3_busy_timeout() on db->conn to choose
 * another value. */
#define CWIST_DB_BUSY_TIMEOUT_MS 5000

// Make SQLite Error type as cwist_error_t
/**
 * @brief Convert an SQLite result code and message into CWIST's JSON error form.
 * @param rc SQLite result code.
 * @param msg SQLite-provided human-readable message.
 * @return JSON-backed CWIST error object.
 */
static cwist_error_t make_sqlite_error(int rc, char *msg) {
    cwist_error_t err = make_error(CWIST_ERR_JSON);
    err.error.err_json = cJSON_CreateObject();
    cJSON_AddNumberToObject(err.error.err_json, "sqlite_rc", rc);
    cJSON_AddStringToObject(err.error.err_json, "message", msg ? msg : "Unknown Error");
    return err;
}

// Open SQLite database file
// 0 on success, -1 on failure
/**
 * @brief Open a SQLite database and wrap the resulting connection in a CWIST handle.
 * @param db Output pointer receiving the allocated database wrapper.
 * @param path Filesystem path or SQLite URI to open.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_db_open(cwist_db **db, const char *path) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);

    // if there's no db or path, return -1
    if (!db || !path) {
        err.error.err_i16 = -1;
        return err;
    }

    *db = NULL;
    // if malloc fails, return -1
    *db = (cwist_db *)cwist_alloc(sizeof(cwist_db));
    if (!*db) {
        err.error.err_i16 = -1;
        return err;
    }

    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX;
    if (strncmp(path, "file:", 5) == 0) flags |= SQLITE_OPEN_URI;
    int rc = sqlite3_open_v2(path, &(*db)->conn, flags, NULL);
    if (rc) {
        cwist_error_t sql_err = make_sqlite_error(rc, (char *)sqlite3_errmsg((*db)->conn));
        sqlite3_close((*db)->conn);
        cwist_free(*db);
        *db = NULL;
        return sql_err;
    }
    sqlite3_busy_timeout((*db)->conn, CWIST_DB_BUSY_TIMEOUT_MS);
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(*db);

    err.error.err_i16 = 0;
    return err;
}

static int db_harden_memory_conn(sqlite3 *conn) {
    int rc = sqlite3_db_config(conn, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, NULL);
    if (rc != SQLITE_OK) return rc;
    rc = sqlite3_db_config(conn, SQLITE_DBCONFIG_DEFENSIVE, 1, NULL);
    if (rc != SQLITE_OK) return rc;
    rc = sqlite3_db_config(conn, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 0, NULL);
    if (rc != SQLITE_OK) return rc;
#ifdef SQLITE_DBCONFIG_ENABLE_ATTACH_WRITE
    rc = sqlite3_db_config(conn, SQLITE_DBCONFIG_ENABLE_ATTACH_WRITE, 0, NULL);
    if (rc != SQLITE_OK) return rc;
#endif
    return SQLITE_OK;
}

static bool db_integrity_ok(sqlite3 *conn) {
    if (!conn) return false;
    sqlite3_stmt *stmt = NULL;
    bool healthy = false;
    if (sqlite3_prepare_v2(conn, "PRAGMA integrity_check;", -1, &stmt, NULL) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char *state = sqlite3_column_text(stmt, 0);
            healthy = (state && strcmp((const char *)state, "ok") == 0);
        }
    }
    if (stmt) sqlite3_finalize(stmt);
    return healthy;
}

/**
 * @brief Open a CWIST database from an in-memory SQLite image.
 *
 * The image is copied into SQLite-owned memory (SQLITE_DESERIALIZE_FREEONCLOSE),
 * so the caller keeps ownership of @p buf.  The handle uses FULLMUTEX,
 * defensive SQLite hardening (TRUSTED_SCHEMA=0, DEFENSIVE=1,
 * ENABLE_LOAD_EXTENSION=0, ENABLE_ATTACH_WRITE=0 when supported), header
 * validation, and PRAGMA integrity_check after deserializing.
 *
 * @param db Receives the handle (NULL on failure).
 * @param buf Serialized SQLite database image.
 * @param len Image length in bytes.
 * @param readonly Non-zero opens the image read-only; zero allows growth.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_db_open_memory(cwist_db **db, const void *buf, size_t len, int readonly) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (db) *db = NULL;
    if (!db || !buf || len < 100 || len > (size_t)INT64_MAX ||
        memcmp(buf, "SQLite format 3\0", 16) != 0) {
        err.error.err_i16 = -1;
        return err;
    }

    *db = (cwist_db *)cwist_alloc(sizeof(cwist_db));
    if (!*db) {
        err.error.err_i16 = -1;
        return err;
    }

    int rc =
        sqlite3_open_v2(":memory:", &(*db)->conn,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, NULL);
    if (rc) {
        cwist_error_t sql_err = make_sqlite_error(rc, (char *)sqlite3_errmsg((*db)->conn));
        sqlite3_close((*db)->conn);
        cwist_free(*db);
        *db = NULL;
        return sql_err;
    }

    /* Harden the connection before exposing it to an untrusted image. */
    rc = db_harden_memory_conn((*db)->conn);
    if (rc != SQLITE_OK) {
        cwist_error_t sql_err = make_sqlite_error(rc, (char *)sqlite3_errmsg((*db)->conn));
        sqlite3_close((*db)->conn);
        cwist_free(*db);
        *db = NULL;
        return sql_err;
    }

    /* Copy into SQLite-owned memory: FREEONCLOSE releases it on
     * sqlite3_close() — including the deserialize failure path. */
    unsigned char *image = (unsigned char *)sqlite3_malloc64((sqlite3_uint64)len);
    if (!image) {
        sqlite3_close((*db)->conn);
        cwist_free(*db);
        *db = NULL;
        err.error.err_i16 = -1;
        return err;
    }
    memcpy(image, buf, len);
    /* An image serialized from a WAL-mode database carries file format
     * versions 2 (header bytes 18, 19); an in-memory database cannot open
     * it (SQLITE_CANTOPEN). It holds only checkpointed pages, so mark the
     * private copy as a rollback-journal image. */
    if (len >= 20 && image[18] == 2 && image[19] == 2) {
        image[18] = 1;
        image[19] = 1;
    }

    unsigned flags = SQLITE_DESERIALIZE_FREEONCLOSE |
                     (readonly ? SQLITE_DESERIALIZE_READONLY : SQLITE_DESERIALIZE_RESIZEABLE);
    rc = sqlite3_deserialize((*db)->conn, "main", image, (sqlite3_int64)len, (sqlite3_int64)len,
                             flags);
    if (rc != SQLITE_OK) {
        cwist_error_t sql_err = make_sqlite_error(rc, (char *)sqlite3_errmsg((*db)->conn));
        sqlite3_close((*db)->conn);
        cwist_free(*db);
        *db = NULL;
        return sql_err;
    }

    if (!db_integrity_ok((*db)->conn)) {
        cwist_error_t sql_err = make_sqlite_error(SQLITE_CORRUPT, "SQLite integrity check failed");
        sqlite3_close((*db)->conn);
        cwist_free(*db);
        *db = NULL;
        return sql_err;
    }

    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(*db);

    err.error.err_i16 = 0;
    return err;
}

/**
 * @brief Serialize a CWIST database into a freshly allocated image buffer.
 * @param db Open database wrapper.
 * @param out Receives the image (free with cwist_free()).
 * @param out_len Receives the image length in bytes.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_db_serialize(cwist_db *db, void **out, size_t *out_len) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!db || !db->conn || !out || !out_len) {
        err.error.err_i16 = -1;
        return err;
    }
    *out = NULL;
    *out_len = 0;

    sqlite3_int64 size = 0;
    unsigned char *image = sqlite3_serialize(db->conn, "main", &size, 0);
    if (!image || size <= 0) {
        if (image) sqlite3_free(image);
        err.error.err_i16 = -1;
        return err;
    }

    /* Copy into cwist-managed memory so callers free uniformly with
     * cwist_free() instead of mixing in sqlite3_free(). */
    void *copy = cwist_alloc((size_t)size);
    if (!copy) {
        sqlite3_free(image);
        err.error.err_i16 = -1;
        return err;
    }
    memcpy(copy, image, (size_t)size);
    sqlite3_free(image);
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(copy);

    *out = copy;
    *out_len = (size_t)size;
    err.error.err_i16 = 0;
    return err;
}

/**
 * @brief Close a CWIST database wrapper and its underlying SQLite connection.
 * @param db Database wrapper to close.
 */
void cwist_db_close(cwist_db *db) {
    if (db) {
        if (db->conn) {
            sqlite3_close(db->conn);
        }
        cwist_free(db);
    }
}

// Execute given SQL command
// return errmsg on failure
/**
 * @brief Execute an arbitrary SQL statement string without returning rows.
 * @param db Open database wrapper.
 * @param sql SQL text to execute.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_db_exec(cwist_db *db, const char *sql) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!db || !db->conn || !sql) {
        err.error.err_i16 = -1;
        return err;
    }

    char *zErrMsg = 0;
    int rc = sqlite3_exec(db->conn, sql, 0, 0, &zErrMsg);

    if (rc != SQLITE_OK) {
        cwist_error_t err = make_sqlite_error(rc, zErrMsg);
        sqlite3_free(zErrMsg);
        return err;
    }

    err.error.err_i16 = 0;
    return err;
}

// Callback for converting rows to JSON
typedef struct {
    cJSON *rows;
    bool oom;
} query_context;

/**
 * @brief Convert one sqlite3_exec callback row into a cJSON object appended to the result array.
 * @param data Query context carrying the destination array.
 * @param argc Number of columns in the row.
 * @param argv Column values as strings or NULL.
 * @param azColName Column names for the current row.
 * @return 0 to continue sqlite3_exec iteration.
 */
static int query_callback(void *data, int argc, char **argv, char **azColName) {
    query_context *ctx = (query_context *)data;
    cJSON *row = cJSON_CreateObject();
    if (!row) {
        ctx->oom = true;
        return 1;
    }

    for (int i = 0; i < argc; i++) {
        cJSON *cell = argv[i] ? cJSON_AddStringToObject(row, azColName[i], argv[i])
                              : cJSON_AddNullToObject(row, azColName[i]);
        if (!cell) {
            cJSON_Delete(row);
            ctx->oom = true;
            return 1;
        }
    }

    if (!cJSON_AddItemToArray(ctx->rows, row)) {
        cJSON_Delete(row);
        ctx->oom = true;
        return 1;
    }
    return 0;
}

// execute a query and store result at result pointer
/**
 * @brief Execute a SQL query and collect every row into a cJSON array.
 * @param db Open database wrapper.
 * @param sql SQL text to execute.
 * @param result Output pointer receiving the cJSON row array.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_db_query(cwist_db *db, const char *sql, cJSON **result) {
    if (!result) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -1;
        return err;
    }
    *result = NULL;
    if (!db || !db->conn || !sql) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -1;
        return err;
    }

    query_context ctx = {.rows = cJSON_CreateArray(), .oom = false};
    if (!ctx.rows) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }

    char *zErrMsg = 0;
    int rc = sqlite3_exec(db->conn, sql, query_callback, &ctx, &zErrMsg);

    if (rc != SQLITE_OK || ctx.oom) {
        cJSON_Delete(ctx.rows);
        if (ctx.oom) {
            sqlite3_free(zErrMsg);
            cwist_error_t err = make_error(CWIST_ERR_INT16);
            err.error.err_i16 = CWIST_ERROR_NOMEM;
            return err;
        }
        cwist_error_t err = make_sqlite_error(rc, zErrMsg);
        sqlite3_free(zErrMsg);
        return err;
    }

    *result = ctx.rows;

    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = 0;
    return err;
}

static cwist_error_t prepare_and_bind_params(cwist_db *db, const char *sql, int n_params,
                                             const char *const *param_values,
                                             sqlite3_stmt **out_stmt) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    *out_stmt = NULL;
    if (!db || !db->conn || !sql || n_params < 0 || (n_params > 0 && !param_values)) {
        err.error.err_i16 = -1;
        return err;
    }

    sqlite3_stmt *stmt = NULL;
    const char *tail = NULL;
    int rc = sqlite3_prepare_v2(db->conn, sql, -1, &stmt, &tail);
    if (rc != SQLITE_OK) {
        return make_sqlite_error(rc, (char *)sqlite3_errmsg(db->conn));
    }

    if (tail) {
        while (*tail && isspace((unsigned char)*tail)) tail++;
        if (*tail != '\0') {
            sqlite3_finalize(stmt);
            err.error.err_i16 = -1;
            return err;
        }
    }

    if (!stmt) {
        if (n_params > 0) {
            err.error.err_i16 = -1;
            return err;
        }
        err.error.err_i16 = 0;
        return err;
    }

    int expected = sqlite3_bind_parameter_count(stmt);
    if (expected != n_params) {
        sqlite3_finalize(stmt);
        err.error.err_i16 = -1;
        return err;
    }

    for (int i = 0; i < n_params; i++) {
        if (!param_values[i]) {
            rc = sqlite3_bind_null(stmt, i + 1);
        } else {
            rc = sqlite3_bind_text(stmt, i + 1, param_values[i], -1, SQLITE_TRANSIENT);
        }
        if (rc != SQLITE_OK) {
            cwist_error_t bind_err = make_sqlite_error(rc, (char *)sqlite3_errmsg(db->conn));
            sqlite3_finalize(stmt);
            return bind_err;
        }
    }

    *out_stmt = stmt;
    err.error.err_i16 = 0;
    return err;
}

/**
 * @brief Execute a parameterized SQL statement without returning rows.
 * @param db Open database wrapper.
 * @param sql Single SQL statement with parameter placeholders.
 * @param n_params Number of parameters.
 * @param param_values Array of nullable parameter value strings.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_db_exec_params(cwist_db *db, const char *sql, int n_params,
                                   const char *const *param_values) {
    sqlite3_stmt *stmt = NULL;
    cwist_error_t prep_err = prepare_and_bind_params(db, sql, n_params, param_values, &stmt);
    if (!cwist_error_is_ok(&prep_err)) return prep_err;
    if (!stmt) return prep_err;

    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    }
    if (rc != SQLITE_DONE) {
        cwist_error_t step_err = make_sqlite_error(rc, (char *)sqlite3_errmsg(db->conn));
        sqlite3_finalize(stmt);
        return step_err;
    }

    rc = sqlite3_finalize(stmt);
    if (rc != SQLITE_OK) {
        return make_sqlite_error(rc, (char *)sqlite3_errmsg(db->conn));
    }

    cwist_error_t ok = make_error(CWIST_ERR_INT16);
    ok.error.err_i16 = 0;
    return ok;
}

/**
 * @brief Execute a parameterized SQL query and collect every row into a cJSON array.
 * @param db Open database wrapper.
 * @param sql Single SQL query with parameter placeholders.
 * @param n_params Number of parameters.
 * @param param_values Array of nullable parameter value strings.
 * @param result Output pointer receiving the cJSON row array.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_db_query_params(cwist_db *db, const char *sql, int n_params,
                                    const char *const *param_values, cJSON **result) {
    if (!result) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -1;
        return err;
    }
    *result = NULL;

    sqlite3_stmt *stmt = NULL;
    cwist_error_t prep_err = prepare_and_bind_params(db, sql, n_params, param_values, &stmt);
    if (!cwist_error_is_ok(&prep_err)) return prep_err;

    cJSON *rows = cJSON_CreateArray();
    if (!rows) {
        sqlite3_finalize(stmt);
        cwist_error_t oom_err = make_error(CWIST_ERR_INT16);
        oom_err.error.err_i16 = CWIST_ERROR_NOMEM;
        return oom_err;
    }

    if (stmt) {
        int col_count = sqlite3_column_count(stmt);
        int rc;
        while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            cJSON *row = cJSON_CreateObject();
            if (!row) goto oom;
            for (int i = 0; i < col_count; i++) {
                const char *col_name = sqlite3_column_name(stmt, i);
                if (!col_name) {
                    cJSON_Delete(row);
                    goto oom;
                }
                cJSON *cell = NULL;
                if (sqlite3_column_type(stmt, i) == SQLITE_NULL) {
                    cell = cJSON_AddNullToObject(row, col_name);
                } else {
                    const unsigned char *text = sqlite3_column_text(stmt, i);
                    cell = text ? cJSON_AddStringToObject(row, col_name, (const char *)text)
                                : cJSON_AddNullToObject(row, col_name);
                }
                if (!cell) {
                    cJSON_Delete(row);
                    goto oom;
                }
            }
            if (!cJSON_AddItemToArray(rows, row)) {
                cJSON_Delete(row);
                goto oom;
            }
        }
        if (rc != SQLITE_DONE) {
            cwist_error_t step_err = make_sqlite_error(rc, (char *)sqlite3_errmsg(db->conn));
            sqlite3_finalize(stmt);
            cJSON_Delete(rows);
            return step_err;
        }
        rc = sqlite3_finalize(stmt);
        if (rc != SQLITE_OK) {
            cJSON_Delete(rows);
            return make_sqlite_error(rc, (char *)sqlite3_errmsg(db->conn));
        }
    }

    *result = rows;
    cwist_error_t ok = make_error(CWIST_ERR_INT16);
    ok.error.err_i16 = 0;
    return ok;

oom:
    sqlite3_finalize(stmt);
    cJSON_Delete(rows);
    cwist_error_t oom_err = make_error(CWIST_ERR_INT16);
    oom_err.error.err_i16 = CWIST_ERROR_NOMEM;
    return oom_err;
}

/* ==========================================================================
 * cwist_db_insert_healed
 * ======================================================================== */

/*
 * Build an INSERT statement from a cJSON object.
 * Returns a heap-allocated (sqlite3_malloc) SQL string, or NULL on failure.
 * The caller must free it with sqlite3_free().
 *
 * String values are escaped with %Q; numbers, booleans and nulls are
 * rendered directly.  Nested objects/arrays are serialised to a JSON
 * string so they can be stored as TEXT.
 */
/**
 * @brief Build an INSERT statement from a cJSON object using SQLite-safe quoting.
 * @param table Destination table name.
 * @param obj JSON object whose fields become columns and values.
 * @return sqlite3_malloc-allocated SQL string, or NULL on failure.
 */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
} sql_buf_t;

static bool sql_buf_append_len(sql_buf_t *b, const char *s, size_t slen) {
    if (slen > SIZE_MAX - b->len - 1) return false;
    size_t need = b->len + slen + 1;
    if (need > b->cap) {
        size_t new_cap = b->cap ? b->cap : 128;
        while (new_cap < need) {
            if (new_cap > SIZE_MAX / 2) {
                new_cap = need;
                break;
            }
            new_cap *= 2;
        }
        char *nb = (char *)sqlite3_realloc64(b->data, (sqlite3_uint64)new_cap);
        if (!nb) return false;
        b->data = nb;
        b->cap = new_cap;
    }
    if (slen > 0) memcpy(b->data + b->len, s, slen);
    b->len += slen;
    b->data[b->len] = '\0';
    return true;
}

static bool sql_buf_append(sql_buf_t *b, const char *s) {
    return sql_buf_append_len(b, s, strlen(s));
}

static void sql_buf_free(sql_buf_t *b) {
    sqlite3_free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static const cwist_schema_field_t *schema_find_field(const cwist_schema_t *schema,
                                                     const char *name) {
    if (!schema || !schema->fields || schema->field_count <= 0 || !name) return NULL;
    for (int i = 0; i < schema->field_count; i++) {
        if (schema->fields[i].name && strcmp(schema->fields[i].name, name) == 0) {
            return &schema->fields[i];
        }
    }
    return NULL;
}

static bool schema_allows_field(const cwist_schema_t *schema, const char *name) {
    if (!schema) return true;
    return schema_find_field(schema, name) != NULL;
}

static char *build_insert_sql(const char *table, const cJSON *obj, const cwist_schema_t *schema) {
    /* Collect column/value fragments. */
    int count = cJSON_GetArraySize((cJSON *)obj);
    if (count <= 0) return NULL;

    sql_buf_t cols_buf = {0};
    sql_buf_t vals_buf = {0};

    const cJSON *child = obj->child;
    bool first = true;
    while (child) {
        if (!child->string) {
            sql_buf_free(&cols_buf);
            sql_buf_free(&vals_buf);
            return NULL;
        }
        for (const cJSON *prev = obj->child; prev != child; prev = prev->next) {
            if (prev->string && strcmp(prev->string, child->string) == 0) {
                sql_buf_free(&cols_buf);
                sql_buf_free(&vals_buf);
                return NULL;
            }
        }
        if (!schema_allows_field(schema, child->string)) {
            child = child->next;
            continue;
        }
        /* Column name - double-quoted for safety */
        char *col_frag = sqlite3_mprintf(first ? "\"%w\"" : ",\"%w\"", child->string);
        if (!col_frag) {
            sql_buf_free(&cols_buf);
            sql_buf_free(&vals_buf);
            return NULL;
        }
        bool col_ok = sql_buf_append(&cols_buf, col_frag);
        sqlite3_free(col_frag);
        if (!col_ok) {
            sql_buf_free(&cols_buf);
            sql_buf_free(&vals_buf);
            return NULL;
        }

        /* Value */
        char *val_frag = NULL;
        if (cJSON_IsString(child)) {
            val_frag = sqlite3_mprintf(first ? "%Q" : ",%Q", child->valuestring);
        } else if (cJSON_IsNumber(child)) {
            if (!cwist_number_double_is_finite(child->valuedouble)) {
                sql_buf_free(&cols_buf);
                sql_buf_free(&vals_buf);
                return NULL;
            }
            char num[64];
            cwist_number_format_double(num, sizeof(num), child->valuedouble);
            val_frag = sqlite3_mprintf(first ? "%s" : ",%s", num);
        } else if (cJSON_IsTrue(child)) {
            val_frag = sqlite3_mprintf(first ? "1" : ",1");
        } else if (cJSON_IsFalse(child)) {
            val_frag = sqlite3_mprintf(first ? "0" : ",0");
        } else if (cJSON_IsNull(child)) {
            val_frag = sqlite3_mprintf(first ? "NULL" : ",NULL");
        } else {
            /* Object / Array -> store as JSON text */
            char *serialised = cJSON_PrintUnformatted(child);
            if (serialised) {
                val_frag = sqlite3_mprintf(first ? "%Q" : ",%Q", serialised);
                cJSON_free(serialised);
            }
        }

        if (!val_frag) {
            sql_buf_free(&cols_buf);
            sql_buf_free(&vals_buf);
            return NULL;
        }
        bool val_ok = sql_buf_append(&vals_buf, val_frag);
        sqlite3_free(val_frag);
        if (!val_ok) {
            sql_buf_free(&cols_buf);
            sql_buf_free(&vals_buf);
            return NULL;
        }

        first = false;
        child = child->next;
    }

    if (first) {
        sql_buf_free(&cols_buf);
        sql_buf_free(&vals_buf);
        return NULL;
    }

    char *sql = sqlite3_mprintf("INSERT INTO \"%w\" (%s) VALUES (%s);", table,
                                cols_buf.data ? cols_buf.data : "",
                                vals_buf.data ? vals_buf.data : "");
    sql_buf_free(&cols_buf);
    sql_buf_free(&vals_buf);
    return sql;
}

/**
 * @brief Heal, validate, and insert a JSON object into a table.
 * @param db Open database wrapper.
 * @param table Destination table name.
 * @param json_str Raw JSON input to heal and insert.
 * @param schema Optional schema used for alignment and validation.
 * @param heal_cfg Optional healing configuration overrides.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_db_insert_healed(cwist_db *db, const char *table, const char *json_str,
                                     const cwist_schema_t *schema,
                                     const cwist_heal_config_t *heal_cfg) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;

    if (!db || !table || !json_str) return err;

    /* Build effective heal config (merge schema if not already set). */
    cwist_heal_config_t effective_cfg;
    if (heal_cfg) {
        effective_cfg = *heal_cfg;
    } else {
        memset(&effective_cfg, 0, sizeof(effective_cfg));
        effective_cfg.threshold = 0.8;
    }
    if (schema && !effective_cfg.schema) effective_cfg.schema = schema;

    /* Step 1: heal the JSON. */
    cwist_heal_result_t healed = cwist_json_heal(json_str, &effective_cfg);
    if (!healed.json) {
        fprintf(stderr, "[CWIST-DB] insert_healed: healing failed for table '%s'\n", table);
        cwist_heal_result_free(&healed);
        return err;
    }

    /* Step 2: strict Zod validation if a schema is provided. */
    cJSON *obj = NULL;
    if (schema) {
        cJSON *validated = NULL;
        cwist_zod_result_t zod = cwist_zod_parse(healed.json, schema, &validated);
        if (zod.valid) {
            zod = cwist_zod_validate_strict(validated, schema);
        }
        if (!zod.valid) {
            fprintf(stderr, "[CWIST-DB] insert_healed: Zod validation failed for table '%s':\n",
                    table);
            cwist_zod_print_errors(&zod);
            if (validated) cJSON_Delete(validated);
            cwist_heal_result_free(&healed);
            return err;
        }
        obj = validated;
        cwist_heal_result_free(&healed);
    } else {
        /* Step 3: parse the healed JSON and build INSERT SQL. */
        obj = cJSON_Parse(healed.json);
        cwist_heal_result_free(&healed);
    }
    if (!obj || !cJSON_IsObject(obj)) {
        if (obj) cJSON_Delete(obj);
        return err;
    }

    char *sql = build_insert_sql(table, obj, schema);
    cJSON_Delete(obj);
    if (!sql) return err;

    /* Step 4: execute. */
    err = cwist_db_exec(db, sql);
    sqlite3_free(sql);
    return err;
}

/* ==========================================================================
 * cwist_db_query_strict
 * ======================================================================== */

static cwist_error_t query_typed_rows(cwist_db *db, const char *sql, cJSON **result,
                                      const cwist_schema_t *schema) {
    if (!db || !db->conn || !sql) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -1;
        return err;
    }

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->conn, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return make_sqlite_error(rc, (char *)sqlite3_errmsg(db->conn));
    }

    cJSON *rows = cJSON_CreateArray();
    if (!rows) {
        sqlite3_finalize(stmt);
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }

    if (stmt) {
        int col_count = sqlite3_column_count(stmt);
        while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            cJSON *row = cJSON_CreateObject();
            if (!row) goto oom;
            for (int i = 0; i < col_count; i++) {
                const char *col_name = sqlite3_column_name(stmt, i);
                if (!col_name) {
                    cJSON_Delete(row);
                    goto oom;
                }
                const cwist_schema_field_t *fd = schema_find_field(schema, col_name);
                cJSON *cell = NULL;
                switch (sqlite3_column_type(stmt, i)) {
                    case SQLITE_INTEGER: {
                        sqlite3_int64 val = sqlite3_column_int64(stmt, i);
                        if (fd && fd->type == CWIST_FIELD_BOOL && (val == 0 || val == 1)) {
                            cell = cJSON_AddBoolToObject(row, col_name, val != 0);
                        } else {
                            cell = cJSON_AddNumberToObject(row, col_name, (double)val);
                        }
                        break;
                    }
                    case SQLITE_FLOAT:
                        cell = cJSON_AddNumberToObject(row, col_name,
                                                       sqlite3_column_double(stmt, i));
                        break;
                    case SQLITE_TEXT: {
                        const unsigned char *text = sqlite3_column_text(stmt, i);
                        int text_bytes = sqlite3_column_bytes(stmt, i);
                        if (!text) {
                            cell = cJSON_AddNullToObject(row, col_name);
                        } else if (fd && (fd->type == CWIST_FIELD_OBJECT ||
                                          fd->type == CWIST_FIELD_ARRAY)) {
                            const char *s = (const char *)text;
                            cJSON *parsed = NULL;
                            if ((text_bytes == 0 || memchr(s, '\0', (size_t)text_bytes) == NULL) &&
                                !cwist_json_has_nul_escape(s)) {
                                parsed = cJSON_ParseWithOpts(s, NULL, true);
                            }
                            if (parsed &&
                                ((fd->type == CWIST_FIELD_OBJECT && cJSON_IsObject(parsed)) ||
                                 (fd->type == CWIST_FIELD_ARRAY && cJSON_IsArray(parsed)))) {
                                if (cJSON_AddItemToObject(row, col_name, parsed)) {
                                    cell = parsed;
                                } else {
                                    cJSON_Delete(parsed);
                                    cell = NULL;
                                }
                            } else {
                                cJSON_Delete(parsed);
                                cell = cJSON_AddStringToObject(row, col_name, s);
                            }
                        } else {
                            cell = cJSON_AddStringToObject(row, col_name, (const char *)text);
                        }
                        break;
                    }
                    case SQLITE_BLOB:
                    case SQLITE_NULL:
                    default:
                        cell = cJSON_AddNullToObject(row, col_name);
                        break;
                }
                if (!cell) {
                    cJSON_Delete(row);
                    goto oom;
                }
            }
            if (!cJSON_AddItemToArray(rows, row)) {
                cJSON_Delete(row);
                goto oom;
            }
        }
        if (rc != SQLITE_DONE) {
            cwist_error_t err = make_sqlite_error(rc, (char *)sqlite3_errmsg(db->conn));
            sqlite3_finalize(stmt);
            cJSON_Delete(rows);
            return err;
        }
        sqlite3_finalize(stmt);
    }

    *result = rows;
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = 0;
    return err;

oom:
    sqlite3_finalize(stmt);
    cJSON_Delete(rows);
    cwist_error_t err_oom = make_error(CWIST_ERR_INT16);
    err_oom.error.err_i16 = CWIST_ERROR_NOMEM;
    return err_oom;
}

/**
 * @brief Execute a query and require the result rows to satisfy a CWIST schema.
 * @param db Open database wrapper.
 * @param sql SQL text to execute.
 * @param result Output pointer receiving the cJSON row array on success.
 * @param schema Schema applied to every returned row.
 * @return Tagged CWIST error describing success or validation failure.
 */
cwist_error_t cwist_db_query_strict(cwist_db *db, const char *sql, cJSON **result,
                                    const cwist_schema_t *schema) {
    if (!result) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -1;
        return err;
    }
    *result = NULL;
    /* When no schema is given, behave identically to cwist_db_query(). */
    if (!schema) return cwist_db_query(db, sql, result);

    cJSON *all = NULL;
    cwist_error_t err = query_typed_rows(db, sql, &all, schema);
    if (!cwist_error_is_ok(&err) || !all) {
        cJSON_Delete(all);
        return err;
    }

    cJSON *conforming = cJSON_CreateArray();
    if (!conforming) {
        cJSON_Delete(all);
        err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -1;
        return err;
    }

    cJSON *row = NULL;
    cJSON_ArrayForEach(row, all) {
        cwist_zod_result_t zod = cwist_zod_validate(row, schema);
        if (zod.valid) {
            cJSON *clone = cJSON_Duplicate(row, 1);
            if (!clone) goto oom;
            if (!cJSON_AddItemToArray(conforming, clone)) {
                cJSON_Delete(clone);
                goto oom;
            }
        }
    }

    cJSON_Delete(all);
    *result = conforming;

    err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = 0;
    return err;

oom:
    cJSON_Delete(all);
    cJSON_Delete(conforming);
    err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    return err;
}
