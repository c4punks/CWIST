/**
 * @file db.c
 * @brief SQLite, connection pool, migrations, NukeDB, db_crypt, PostgreSQL, and MySQL bindings.
 */
#include "util.h"

static const napi_type_tag TAG_DB = {0x81b4c6157cf82e4eULL, 0xcf3cc3f92a965f33ULL};
static const napi_type_tag TAG_DB_POOL = {0x88eac760c6b3b5b6ULL, 0x0c8d0525c0db85acULL};
static const napi_type_tag TAG_PG = {0x50cbc36c1b0b25cdULL, 0x3de6e96e9f743501ULL};
static const napi_type_tag TAG_MYSQL = {0x76582399988be23fULL, 0x9fa3a5a8173969e8ULL};

#include <limits.h>
#include <stdint.h>

/* --- Error and conversion helpers ----------------------------------------- */

static napi_value throw_cwist_error(napi_env env, cwist_error_t err, const char *what) {
    char message[512];
    if (err.errtype == CWIST_ERR_INT16) {
        snprintf(message, sizeof(message), "%s (code %d)", what, (int)err.error.err_i16);
    } else if (err.errtype == CWIST_ERR_INT32) {
        snprintf(message, sizeof(message), "%s (code %d)", what, (int)err.error.err_i32);
    } else if (err.errtype == CWIST_ERR_JSON && err.error.err_json) {
        char *json = cJSON_PrintUnformatted(err.error.err_json);
        snprintf(message, sizeof(message), "%s: %s", what, json ? json : "error");
        cJSON_free(json);
    } else {
        snprintf(message, sizeof(message), "%s", what);
    }
    (void)take_error(err);
    return throw_error(env, message);
}

static napi_value rows_to_js_json(napi_env env, cJSON *rows) {
    napi_value out = NULL;
    if (!rows) {
        NAPI_OK(env, napi_create_string_utf8(env, "[]", 2, &out));
        return out;
    }
    char *json = cJSON_PrintUnformatted(rows);
    cJSON_Delete(rows);
    if (!json) return throw_error(env, "cwist: out of memory");
    napi_status st = napi_create_string_utf8(env, json, NAPI_AUTO_LENGTH, &out);
    cJSON_free(json);
    if (st != napi_ok) return throw_error(env, "cwist: cannot return query rows");
    return out;
}

typedef struct sql_params {
    int count;
    const char **values;
    char **owned;
} sql_params;

static void sql_params_free(sql_params *p) {
    if (!p) return;
    for (int i = 0; i < p->count; i++) free(p->owned[i]);
    free(p->owned);
    free(p->values);
    p->count = 0;
    p->owned = NULL;
    p->values = NULL;
}

/* Read an array of nullable UTF-8 strings into @p out. */
static bool read_sql_params(napi_env env, napi_value value, sql_params *out) {
    memset(out, 0, sizeof(*out));
    bool is_array = false;
    if (napi_is_array(env, value, &is_array) != napi_ok || !is_array) {
        throw_error(env, "cwist: SQL parameters must be an array");
        return false;
    }
    uint32_t length = 0;
    if (napi_get_array_length(env, value, &length) != napi_ok) {
        throw_error(env, "cwist: cannot read SQL parameter array length");
        return false;
    }
    if (length > (uint32_t)INT_MAX) {
        throw_error(env, "cwist: too many SQL parameters");
        return false;
    }
    if (length == 0) return true;
    out->values = calloc(length, sizeof(out->values[0]));
    out->owned = calloc(length, sizeof(out->owned[0]));
    if (!out->values || !out->owned) {
        sql_params_free(out);
        throw_error(env, "cwist: out of memory");
        return false;
    }
    out->count = (int)length;
    for (uint32_t i = 0; i < length; i++) {
        napi_value item;
        napi_valuetype type = napi_undefined;
        if (napi_get_element(env, value, i, &item) != napi_ok ||
            napi_typeof(env, item, &type) != napi_ok) {
            sql_params_free(out);
            throw_error(env, "cwist: cannot read SQL parameter");
            return false;
        }
        if (type == napi_null || type == napi_undefined) {
            out->values[i] = NULL;
            out->owned[i] = NULL;
        } else if (type == napi_string) {
            char *text = get_text(env, item);
            if (!text) {
                sql_params_free(out);
                return false;
            }
            out->owned[i] = text;
            out->values[i] = text;
        } else {
            sql_params_free(out);
            napi_throw_type_error(env, NULL, "SQL parameters must be strings or null");
            return false;
        }
    }
    return true;
}

static bool read_buffer_arg(napi_env env, napi_value value, const unsigned char **data,
                            size_t *len) {
    bool is_buf = false;
    if (napi_is_buffer(env, value, &is_buf) != napi_ok || !is_buf) {
        napi_throw_type_error(env, NULL, "expected a Buffer");
        return false;
    }
    void *ptr = NULL;
    size_t n = 0;
    if (napi_get_buffer_info(env, value, &ptr, &n) != napi_ok) {
        throw_error(env, "cwist: cannot read Buffer");
        return false;
    }
    *data = ptr ? (const unsigned char *)ptr : (const unsigned char *)"";
    *len = n;
    return true;
}

/* --- SQLite handle and pool lifetimes ------------------------------------- */

typedef enum { DB_OWNED, DB_POOLED, DB_BORROWED } db_kind_t;

typedef struct js_db_pool {
    cwist_db_pool_t *pool;
    size_t refs;
    size_t leased;
    bool closing;
} js_db_pool;

typedef struct js_db {
    cwist_db *db;
    cwist_db inline_db; /* Used only when kind == DB_BORROWED (e.g. NukeDB). */
    js_db_pool *pool;   /* Set only when kind == DB_POOLED. */
    db_kind_t kind;
    bool closed;
} js_db;

static void pool_maybe_destroy(js_db_pool *p) {
    if (p->closing && p->pool && p->leased == 0) {
        cwist_db_pool_destroy(p->pool);
        p->pool = NULL;
    }
}

static void pool_ref(js_db_pool *p) {
    p->refs++;
}

static void pool_unref(js_db_pool *p) {
    if (--p->refs != 0) return;
    p->closing = true;
    pool_maybe_destroy(p);
    free(p);
}

static void db_pool_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_db_pool *p = (js_db_pool *)data;
    p->closing = true;
    pool_maybe_destroy(p);
    pool_unref(p);
}

static void db_release_native(js_db *h) {
    if (h->closed) return;
    h->closed = true;
    if (h->kind == DB_OWNED) {
        if (h->db) cwist_db_close(h->db);
        h->db = NULL;
    } else if (h->kind == DB_POOLED) {
        js_db_pool *p = h->pool;
        if (p && p->pool && h->db) {
            cwist_db_pool_release(p->pool, h->db);
            p->leased--;
            pool_maybe_destroy(p);
        }
        h->db = NULL;
        h->pool = NULL;
        if (p) pool_unref(p);
    } else {
        h->db = NULL;
        h->inline_db.conn = NULL;
    }
}

static void db_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_db *h = (js_db *)data;
    db_release_native(h);
    free(h);
}

static js_db *require_open_db(napi_env env, napi_value value) {
    js_db *h = get_handle(env, value, &TAG_DB);
    if (!h) return NULL;
    if (h->closed || !h->db || !h->db->conn) {
        throw_error(env, "cwist: database handle is closed");
        return NULL;
    }
    return h;
}

static js_db_pool *require_open_pool(napi_env env, napi_value value) {
    js_db_pool *p = get_handle(env, value, &TAG_DB_POOL);
    if (!p) return NULL;
    if (p->closing || !p->pool) {
        throw_error(env, "cwist: database pool is closed");
        return NULL;
    }
    return p;
}

cwist_db_pool_t *unwrap_db_pool(napi_env env, napi_value value) {
    js_db_pool *p = get_handle(env, value, &TAG_DB_POOL);
    return p ? p->pool : NULL;
}

static napi_value wrap_db(napi_env env, js_db *h) {
    napi_value handle = NULL;
    if (make_handle(env, h, db_finalize, &TAG_DB, &handle) != napi_ok) {
        db_release_native(h);
        free(h);
        return throw_error(env, "cwist: cannot create database handle");
    }
    return handle;
}

/* --- SQLite functions ----------------------------------------------------- */

/* dbOpen(path) -> handle */
static napi_value db_open(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    char *path = get_text(env, argv[0]);
    if (!path) return NULL;
    cwist_db *raw = NULL;
    cwist_error_t err = cwist_db_open(&raw, path);
    free(path);
    if (!cwist_error_is_ok(&err) || !raw) {
        if (raw) cwist_db_close(raw);
        return throw_cwist_error(env, err, "cwist_db_open failed");
    }
    (void)take_error(err);
    js_db *h = calloc(1, sizeof(*h));
    if (!h) {
        cwist_db_close(raw);
        return throw_error(env, "cwist: out of memory");
    }
    h->db = raw;
    h->kind = DB_OWNED;
    return wrap_db(env, h);
}

/* dbClose(db) */
static napi_value db_close(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_db *h = get_handle(env, argv[0], &TAG_DB);
    if (!h) return NULL;
    db_release_native(h);
    return NULL;
}

/* dbExec(db, sql) */
static napi_value db_exec(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_db *h = require_open_db(env, argv[0]);
    char *sql = h ? get_text(env, argv[1]) : NULL;
    if (!sql) return NULL;
    cwist_error_t err = cwist_db_exec(h->db, sql);
    free(sql);
    if (!cwist_error_is_ok(&err)) return throw_cwist_error(env, err, "cwist_db_exec failed");
    (void)take_error(err);
    return NULL;
}

/* dbExecParams(db, sql, params) */
static napi_value db_exec_params(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_db *h = require_open_db(env, argv[0]);
    char *sql = h ? get_text(env, argv[1]) : NULL;
    if (!sql) return NULL;
    sql_params params;
    if (!read_sql_params(env, argv[2], &params)) {
        free(sql);
        return NULL;
    }
    cwist_error_t err = cwist_db_exec_params(h->db, sql, params.count, params.values);
    sql_params_free(&params);
    free(sql);
    if (!cwist_error_is_ok(&err)) {
        return throw_cwist_error(env, err, "cwist_db_exec_params failed");
    }
    (void)take_error(err);
    return NULL;
}

/* dbQuery(db, sql) -> JSON string of row array */
static napi_value db_query(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_db *h = require_open_db(env, argv[0]);
    char *sql = h ? get_text(env, argv[1]) : NULL;
    if (!sql) return NULL;
    cJSON *rows = NULL;
    cwist_error_t err = cwist_db_query(h->db, sql, &rows);
    free(sql);
    if (!cwist_error_is_ok(&err)) {
        cJSON_Delete(rows);
        return throw_cwist_error(env, err, "cwist_db_query failed");
    }
    (void)take_error(err);
    return rows_to_js_json(env, rows);
}

/* dbQueryParams(db, sql, params) -> JSON string of row array */
static napi_value db_query_params(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_db *h = require_open_db(env, argv[0]);
    char *sql = h ? get_text(env, argv[1]) : NULL;
    if (!sql) return NULL;
    sql_params params;
    if (!read_sql_params(env, argv[2], &params)) {
        free(sql);
        return NULL;
    }
    cJSON *rows = NULL;
    cwist_error_t err = cwist_db_query_params(h->db, sql, params.count, params.values, &rows);
    sql_params_free(&params);
    free(sql);
    if (!cwist_error_is_ok(&err)) {
        cJSON_Delete(rows);
        return throw_cwist_error(env, err, "cwist_db_query_params failed");
    }
    (void)take_error(err);
    return rows_to_js_json(env, rows);
}

/* --- SQLite pool functions ------------------------------------------------ */

/* dbPoolCreate(path, maxConns) -> handle */
static napi_value db_pool_create(napi_env env, napi_callback_info info) {
    napi_value argv[2], handle = NULL;
    uint32_t max_conns = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &max_conns));
    if (max_conns == 0) return throw_error(env, "cwist: maxConns must be at least 1");
    char *path = get_text(env, argv[0]);
    if (!path) return NULL;
    cwist_db_pool_t *raw = cwist_db_pool_create(path, (size_t)max_conns);
    free(path);
    if (!raw) return throw_error(env, "cwist_db_pool_create failed");
    js_db_pool *p = calloc(1, sizeof(*p));
    if (!p) {
        cwist_db_pool_destroy(raw);
        return throw_error(env, "cwist: out of memory");
    }
    p->pool = raw;
    p->refs = 1;
    if (make_handle(env, p, db_pool_finalize, &TAG_DB_POOL, &handle) != napi_ok) {
        cwist_db_pool_destroy(raw);
        free(p);
        return throw_error(env, "cwist: cannot create pool handle");
    }
    return handle;
}

/* dbPoolDestroy(pool[, timeoutMs]) -> boolean */
static napi_value db_pool_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    size_t argc = 2;
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 1) {
        return throw_error(env, "cwist: wrong number of arguments");
    }
    js_db_pool *p = get_handle(env, argv[0], &TAG_DB_POOL);
    if (!p) return NULL;
    bool use_timeout = false;
    int32_t timeout_ms = -1;
    if (argc >= 2) {
        napi_valuetype type = napi_undefined;
        if (napi_typeof(env, argv[1], &type) != napi_ok) {
            return throw_error(env, "cwist: cannot inspect timeout argument");
        }
        if (type != napi_undefined && type != napi_null) {
            NAPI_OK(env, napi_get_value_int32(env, argv[1], &timeout_ms));
            use_timeout = true;
        }
    }
    bool destroyed = false;
    p->closing = true;
    if (use_timeout) {
        if (p->pool) {
            destroyed = cwist_db_pool_destroy_timeout(p->pool, (int)timeout_ms);
            if (destroyed) p->pool = NULL;
        } else {
            destroyed = true;
        }
    } else {
        pool_maybe_destroy(p);
        destroyed = (p->pool == NULL);
    }
    NAPI_OK(env, napi_get_boolean(env, destroyed, &out));
    return out;
}

/* dbPoolAcquire(pool, timeoutMs) -> db handle or null on timeout/error */
static napi_value db_pool_acquire(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    int32_t timeout_ms = -1;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_db_pool *p = require_open_pool(env, argv[0]);
    if (!p) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &timeout_ms));
    cwist_db *raw = timeout_ms < 0 ? cwist_db_pool_acquire(p->pool)
                                   : cwist_db_pool_acquire_timeout(p->pool, (int)timeout_ms);
    if (!raw) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    js_db *h = calloc(1, sizeof(*h));
    if (!h) {
        cwist_db_pool_release(p->pool, raw);
        return throw_error(env, "cwist: out of memory");
    }
    h->db = raw;
    h->pool = p;
    h->kind = DB_POOLED;
    pool_ref(p);
    p->leased++;
    return wrap_db(env, h);
}

/* dbPoolRelease(db) */
static napi_value db_pool_release(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_db *h = get_handle(env, argv[0], &TAG_DB);
    if (!h) return NULL;
    if (h->kind != DB_POOLED) {
        return throw_error(env, "cwist: handle was not acquired from a pool");
    }
    db_release_native(h);
    return NULL;
}

/* dbPoolInUse(pool) -> number */
static napi_value db_pool_in_use(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_db_pool *p = get_handle(env, argv[0], &TAG_DB_POOL);
    if (!p) return NULL;
    size_t count = p->pool ? cwist_db_pool_in_use(p->pool) : 0;
    NAPI_OK(env, napi_create_double(env, (double)count, &out));
    return out;
}

/* dbPoolExec(pool, sql) */
static napi_value db_pool_exec(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_db_pool *p = require_open_pool(env, argv[0]);
    char *sql = p ? get_text(env, argv[1]) : NULL;
    if (!sql) return NULL;
    cwist_error_t err = cwist_db_pool_exec(p->pool, sql);
    free(sql);
    if (!cwist_error_is_ok(&err)) return throw_cwist_error(env, err, "cwist_db_pool_exec failed");
    (void)take_error(err);
    return NULL;
}

/* dbPoolExecParams(pool, sql, params) */
static napi_value db_pool_exec_params(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_db_pool *p = require_open_pool(env, argv[0]);
    char *sql = p ? get_text(env, argv[1]) : NULL;
    if (!sql) return NULL;
    sql_params params;
    if (!read_sql_params(env, argv[2], &params)) {
        free(sql);
        return NULL;
    }
    cwist_error_t err = cwist_db_pool_exec_params(p->pool, sql, params.count, params.values);
    sql_params_free(&params);
    free(sql);
    if (!cwist_error_is_ok(&err)) {
        return throw_cwist_error(env, err, "cwist_db_pool_exec_params failed");
    }
    (void)take_error(err);
    return NULL;
}

/* dbPoolQuery(pool, sql) -> JSON string of row array */
static napi_value db_pool_query(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_db_pool *p = require_open_pool(env, argv[0]);
    char *sql = p ? get_text(env, argv[1]) : NULL;
    if (!sql) return NULL;
    cJSON *rows = NULL;
    cwist_error_t err = cwist_db_pool_query(p->pool, sql, &rows);
    free(sql);
    if (!cwist_error_is_ok(&err)) {
        cJSON_Delete(rows);
        return throw_cwist_error(env, err, "cwist_db_pool_query failed");
    }
    (void)take_error(err);
    return rows_to_js_json(env, rows);
}

/* dbPoolQueryParams(pool, sql, params) -> JSON string of row array */
static napi_value db_pool_query_params(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_db_pool *p = require_open_pool(env, argv[0]);
    char *sql = p ? get_text(env, argv[1]) : NULL;
    if (!sql) return NULL;
    sql_params params;
    if (!read_sql_params(env, argv[2], &params)) {
        free(sql);
        return NULL;
    }
    cJSON *rows = NULL;
    cwist_error_t err =
        cwist_db_pool_query_params(p->pool, sql, params.count, params.values, &rows);
    sql_params_free(&params);
    free(sql);
    if (!cwist_error_is_ok(&err)) {
        cJSON_Delete(rows);
        return throw_cwist_error(env, err, "cwist_db_pool_query_params failed");
    }
    (void)take_error(err);
    return rows_to_js_json(env, rows);
}

/* --- Migrations ----------------------------------------------------------- */

typedef struct migration_list {
    cwist_migration_t *items;
    int count;
} migration_list;

static void migration_list_free(migration_list *list) {
    if (!list) return;
    for (int i = 0; i < list->count; i++) {
        free((char *)list->items[i].name);
        free((char *)list->items[i].up_sql);
        free((char *)list->items[i].down_sql);
    }
    free(list->items);
    list->items = NULL;
    list->count = 0;
}

/* Read [[version, name, upSql, downSqlOrNull], ...]. */
static bool read_migrations(napi_env env, napi_value value, migration_list *out) {
    memset(out, 0, sizeof(*out));
    bool is_array = false;
    if (napi_is_array(env, value, &is_array) != napi_ok || !is_array) {
        throw_error(env, "cwist: migrations must be an array");
        return false;
    }
    uint32_t length = 0;
    if (napi_get_array_length(env, value, &length) != napi_ok) {
        throw_error(env, "cwist: cannot read migrations length");
        return false;
    }
    if (length > (uint32_t)INT_MAX) {
        throw_error(env, "cwist: too many migrations");
        return false;
    }
    if (length == 0) return true;
    out->items = calloc(length, sizeof(out->items[0]));
    if (!out->items) {
        throw_error(env, "cwist: out of memory");
        return false;
    }
    out->count = (int)length;
    for (uint32_t i = 0; i < length; i++) {
        napi_value entry, field;
        uint32_t elen = 0;
        int32_t version = 0;
        napi_valuetype down_type = napi_undefined;
        if (napi_get_element(env, value, i, &entry) != napi_ok ||
            napi_get_array_length(env, entry, &elen) != napi_ok || elen < 4 ||
            napi_get_element(env, entry, 0, &field) != napi_ok ||
            napi_get_value_int32(env, field, &version) != napi_ok) {
            migration_list_free(out);
            throw_error(env, "cwist: invalid migration entry");
            return false;
        }
        out->items[i].version = (int)version;
        if (napi_get_element(env, entry, 1, &field) != napi_ok) {
            migration_list_free(out);
            throw_error(env, "cwist: invalid migration name");
            return false;
        }
        char *name = get_text(env, field);
        if (!name) {
            migration_list_free(out);
            return false;
        }
        out->items[i].name = name;
        if (napi_get_element(env, entry, 2, &field) != napi_ok) {
            migration_list_free(out);
            throw_error(env, "cwist: invalid migration up SQL");
            return false;
        }
        char *up_sql = get_text(env, field);
        if (!up_sql) {
            migration_list_free(out);
            return false;
        }
        out->items[i].up_sql = up_sql;
        if (napi_get_element(env, entry, 3, &field) != napi_ok ||
            napi_typeof(env, field, &down_type) != napi_ok) {
            migration_list_free(out);
            throw_error(env, "cwist: invalid migration down SQL");
            return false;
        }
        if (down_type != napi_null && down_type != napi_undefined) {
            char *down_sql = get_text(env, field);
            if (!down_sql) {
                migration_list_free(out);
                return false;
            }
            out->items[i].down_sql = down_sql;
        }
    }
    return true;
}

/* migrateUp(db, migrations) -> 0 on success */
static napi_value migrate_up(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_db *h = require_open_db(env, argv[0]);
    if (!h) return NULL;
    migration_list list;
    if (!read_migrations(env, argv[1], &list)) return NULL;
    int rc = cwist_migrate_up(h->db->conn, list.items, list.count);
    migration_list_free(&list);
    if (rc != CWIST_MIGRATE_OK) {
        char msg[96];
        snprintf(msg, sizeof(msg), "cwist_migrate_up failed (code %d)", rc);
        return throw_error(env, msg);
    }
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

/* migrateDown(db, migrations, steps) -> 0 on success */
static napi_value migrate_down(napi_env env, napi_callback_info info) {
    napi_value argv[3], out = NULL;
    int32_t steps = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_db *h = require_open_db(env, argv[0]);
    if (!h) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[2], &steps));
    migration_list list;
    if (!read_migrations(env, argv[1], &list)) return NULL;
    int rc = cwist_migrate_down(h->db->conn, list.items, list.count, (int)steps);
    migration_list_free(&list);
    if (rc != CWIST_MIGRATE_OK) {
        char msg[96];
        snprintf(msg, sizeof(msg), "cwist_migrate_down failed (code %d)", rc);
        return throw_error(env, msg);
    }
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

/* migrateVersion(db) -> current schema version */
static napi_value migrate_version(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_db *h = require_open_db(env, argv[0]);
    if (!h) return NULL;
    int version = cwist_migrate_version(h->db->conn);
    if (version < 0) return throw_error(env, "cwist_migrate_version failed");
    NAPI_OK(env, napi_create_int32(env, version, &out));
    return out;
}

/* --- NukeDB --------------------------------------------------------------- */

/* nukeInit(diskPath, syncIntervalMs) */
static napi_value nuke_init(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t sync_ms = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &sync_ms));
    char *path = get_text(env, argv[0]);
    if (!path) return NULL;
    int rc = cwist_nuke_init(path, (int)sync_ms);
    free(path);
    if (rc != CWIST_NUKE_OK) {
        char msg[96];
        snprintf(msg, sizeof(msg), "cwist_nuke_init failed (code %d)", rc);
        return throw_error(env, msg);
    }
    return NULL;
}

/* nukeClose() */
static napi_value nuke_close(napi_env env, napi_callback_info info) {
    (void)env;
    (void)info;
    cwist_nuke_close();
    return NULL;
}

/* nukeGetDb() -> borrowed db handle or null */
static napi_value nuke_get_db(napi_env env, napi_callback_info info) {
    (void)info;
    sqlite3 *conn = cwist_nuke_get_db();
    if (!conn) {
        napi_value out = NULL;
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    js_db *h = calloc(1, sizeof(*h));
    if (!h) return throw_error(env, "cwist: out of memory");
    h->inline_db.conn = conn;
    h->db = &h->inline_db;
    h->kind = DB_BORROWED;
    return wrap_db(env, h);
}

/* nukeForceDiskMode() */
static napi_value nuke_force_disk_mode(napi_env env, napi_callback_info info) {
    (void)info;
    int rc = cwist_nuke_force_disk_mode();
    if (rc != 0) return throw_error(env, "cwist_nuke_force_disk_mode failed");
    return NULL;
}

/* --- db_crypt ------------------------------------------------------------- */

static bool read_crypt_ctx(napi_env env, napi_value value, cwist_db_crypt_ctx_t *ctx) {
    const unsigned char *key = NULL;
    size_t key_len = 0;
    if (!read_buffer_arg(env, value, &key, &key_len)) return false;
    if (key_len != CWIST_DB_CRYPT_KEY_LEN) {
        napi_throw_range_error(env, NULL, "encryption key must be exactly 32 bytes");
        return false;
    }
    memcpy(ctx->kek, key, CWIST_DB_CRYPT_KEY_LEN);
    return true;
}

/* dbCryptSeal(keyBuf, plaintextBuf) -> sealed Buffer */
static napi_value db_crypt_seal(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_db_crypt_ctx_t ctx;
    const unsigned char *data = NULL;
    size_t len = 0;
    if (!read_crypt_ctx(env, argv[0], &ctx) || !read_buffer_arg(env, argv[1], &data, &len)) {
        return NULL;
    }
    size_t out_len = 0;
    unsigned char *sealed = cwist_db_crypt_seal(&ctx, data, len, &out_len);
    if (!sealed) return throw_error(env, "cwist_db_crypt_seal failed");
    napi_status st = napi_create_buffer_copy(env, out_len, sealed, NULL, &out);
    free(sealed);
    if (st != napi_ok) return throw_error(env, "cwist: cannot allocate sealed Buffer");
    return out;
}

/* dbCryptOpen(keyBuf, blobBuf) -> plaintext Buffer */
static napi_value db_crypt_open(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_db_crypt_ctx_t ctx;
    const unsigned char *blob = NULL;
    size_t blob_len = 0;
    if (!read_crypt_ctx(env, argv[0], &ctx) || !read_buffer_arg(env, argv[1], &blob, &blob_len)) {
        return NULL;
    }
    size_t out_len = 0;
    unsigned char *plain = cwist_db_crypt_open(&ctx, blob, blob_len, &out_len);
    if (!plain) return throw_error(env, "cwist_db_crypt_open failed");
    napi_status st = napi_create_buffer_copy(env, out_len, plain, NULL, &out);
    free(plain);
    if (st != napi_ok) return throw_error(env, "cwist: cannot allocate plaintext Buffer");
    return out;
}

/* --- PostgreSQL ----------------------------------------------------------- */

typedef struct js_pg {
    cwist_pg_t *conn;
    bool closed;
} js_pg;

static void pg_release_native(js_pg *h) {
    if (h->closed) return;
    h->closed = true;
    if (h->conn) cwist_pg_disconnect(h->conn);
    h->conn = NULL;
}

static void pg_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_pg *h = (js_pg *)data;
    pg_release_native(h);
    free(h);
}

static js_pg *require_open_pg(napi_env env, napi_value value) {
    js_pg *h = get_handle(env, value, &TAG_PG);
    if (!h) return NULL;
    if (h->closed || !h->conn) {
        throw_error(env, "cwist: PostgreSQL connection is closed");
        return NULL;
    }
    return h;
}

/* pgConnect(conninfo) -> handle */
static napi_value pg_connect(napi_env env, napi_callback_info info) {
    napi_value argv[1], handle = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    char *conninfo = get_text(env, argv[0]);
    if (!conninfo) return NULL;
    cwist_pg_t *raw = cwist_pg_connect(conninfo);
    free(conninfo);
    if (!raw) return throw_error(env, "cwist_pg_connect failed");
    js_pg *h = calloc(1, sizeof(*h));
    if (!h) {
        cwist_pg_disconnect(raw);
        return throw_error(env, "cwist: out of memory");
    }
    h->conn = raw;
    if (make_handle(env, h, pg_finalize, &TAG_PG, &handle) != napi_ok) {
        pg_release_native(h);
        free(h);
        return throw_error(env, "cwist: cannot create PostgreSQL handle");
    }
    return handle;
}

/* pgDisconnect(pg) */
static napi_value pg_disconnect(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_pg *h = get_handle(env, argv[0], &TAG_PG);
    if (!h) return NULL;
    pg_release_native(h);
    return NULL;
}

/* pgIsConnected(pg) -> bool */
static napi_value pg_is_connected(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_pg *h = get_handle(env, argv[0], &TAG_PG);
    if (!h) return NULL;
    bool ok = !h->closed && h->conn && cwist_pg_is_connected(h->conn);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

/* pgExec(pg, sql) */
static napi_value pg_exec(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_pg *h = require_open_pg(env, argv[0]);
    char *sql = h ? get_text(env, argv[1]) : NULL;
    if (!sql) return NULL;
    cwist_error_t err = cwist_pg_exec(h->conn, sql);
    free(sql);
    if (!cwist_error_is_ok(&err)) {
        const char *detail = cwist_pg_last_error(h->conn);
        return throw_cwist_error(env, err,
                                 (detail && detail[0]) ? detail : "cwist_pg_exec failed");
    }
    (void)take_error(err);
    return NULL;
}

/* pgExecParams(pg, sql, params) -> JSON string of row array */
static napi_value pg_exec_params(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_pg *h = require_open_pg(env, argv[0]);
    char *sql = h ? get_text(env, argv[1]) : NULL;
    if (!sql) return NULL;
    sql_params params;
    if (!read_sql_params(env, argv[2], &params)) {
        free(sql);
        return NULL;
    }
    cJSON *rows = NULL;
    cwist_error_t err = cwist_pg_exec_params(h->conn, sql, params.count, params.values, &rows);
    sql_params_free(&params);
    free(sql);
    if (!cwist_error_is_ok(&err)) {
        cJSON_Delete(rows);
        const char *detail = cwist_pg_last_error(h->conn);
        return throw_cwist_error(env, err,
                                 (detail && detail[0]) ? detail : "cwist_pg_exec_params failed");
    }
    (void)take_error(err);
    return rows_to_js_json(env, rows);
}

/* pgBegin(pg) */
static napi_value pg_begin(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_pg *h = require_open_pg(env, argv[0]);
    if (!h) return NULL;
    cwist_error_t err = cwist_pg_begin(h->conn);
    if (!cwist_error_is_ok(&err)) return throw_cwist_error(env, err, "cwist_pg_begin failed");
    (void)take_error(err);
    return NULL;
}

/* pgCommit(pg) */
static napi_value pg_commit(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_pg *h = require_open_pg(env, argv[0]);
    if (!h) return NULL;
    cwist_error_t err = cwist_pg_commit(h->conn);
    if (!cwist_error_is_ok(&err)) return throw_cwist_error(env, err, "cwist_pg_commit failed");
    (void)take_error(err);
    return NULL;
}

/* pgRollback(pg) */
static napi_value pg_rollback(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_pg *h = require_open_pg(env, argv[0]);
    if (!h) return NULL;
    cwist_error_t err = cwist_pg_rollback(h->conn);
    if (!cwist_error_is_ok(&err)) return throw_cwist_error(env, err, "cwist_pg_rollback failed");
    (void)take_error(err);
    return NULL;
}

/* pgLastError(pg) -> string */
static napi_value pg_last_error(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_pg *h = get_handle(env, argv[0], &TAG_PG);
    if (!h) return NULL;
    const char *msg = (!h->closed && h->conn) ? cwist_pg_last_error(h->conn) : "";
    NAPI_OK(env, napi_create_string_utf8(env, msg ? msg : "", NAPI_AUTO_LENGTH, &out));
    return out;
}

/* pgPing(pg) -> bool */
static napi_value pg_ping(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_pg *h = require_open_pg(env, argv[0]);
    if (!h) return NULL;
    NAPI_OK(env, napi_get_boolean(env, cwist_pg_ping(h->conn), &out));
    return out;
}

/* pgSetTimeoutMs(pg, timeoutMs) */
static napi_value pg_set_timeout_ms(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t timeout_ms = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_pg *h = require_open_pg(env, argv[0]);
    if (!h) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &timeout_ms));
    cwist_pg_set_timeout_ms(h->conn, (int)timeout_ms);
    return NULL;
}

/* --- MySQL ---------------------------------------------------------------- */

typedef struct js_mysql {
    cwist_mysql_t *conn;
    bool closed;
} js_mysql;

static void mysql_release_native(js_mysql *h) {
    if (h->closed) return;
    h->closed = true;
    if (h->conn) cwist_mysql_disconnect(h->conn);
    h->conn = NULL;
}

static void mysql_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_mysql *h = (js_mysql *)data;
    mysql_release_native(h);
    free(h);
}

static js_mysql *require_open_mysql(napi_env env, napi_value value) {
    js_mysql *h = get_handle(env, value, &TAG_MYSQL);
    if (!h) return NULL;
    if (h->closed || !h->conn) {
        throw_error(env, "cwist: MySQL connection is closed");
        return NULL;
    }
    return h;
}

/* mysqlConnect(conninfo) -> handle */
static napi_value mysql_connect(napi_env env, napi_callback_info info) {
    napi_value argv[1], handle = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    char *conninfo = get_text(env, argv[0]);
    if (!conninfo) return NULL;
    cwist_mysql_t *raw = cwist_mysql_connect(conninfo);
    free(conninfo);
    if (!raw) return throw_error(env, "cwist_mysql_connect failed");
    js_mysql *h = calloc(1, sizeof(*h));
    if (!h) {
        cwist_mysql_disconnect(raw);
        return throw_error(env, "cwist: out of memory");
    }
    h->conn = raw;
    if (make_handle(env, h, mysql_finalize, &TAG_MYSQL, &handle) != napi_ok) {
        mysql_release_native(h);
        free(h);
        return throw_error(env, "cwist: cannot create MySQL handle");
    }
    return handle;
}

/* mysqlDisconnect(mysql) */
static napi_value mysql_disconnect(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_mysql *h = get_handle(env, argv[0], &TAG_MYSQL);
    if (!h) return NULL;
    mysql_release_native(h);
    return NULL;
}

/* mysqlIsConnected(mysql) -> bool */
static napi_value mysql_is_connected(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_mysql *h = get_handle(env, argv[0], &TAG_MYSQL);
    if (!h) return NULL;
    bool ok = !h->closed && h->conn && cwist_mysql_is_connected(h->conn);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

/* mysqlExec(mysql, sql) */
static napi_value mysql_exec(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_mysql *h = require_open_mysql(env, argv[0]);
    char *sql = h ? get_text(env, argv[1]) : NULL;
    if (!sql) return NULL;
    cwist_error_t err = cwist_mysql_exec(h->conn, sql);
    free(sql);
    if (!cwist_error_is_ok(&err)) {
        const char *detail = cwist_mysql_last_error(h->conn);
        return throw_cwist_error(env, err,
                                 (detail && detail[0]) ? detail : "cwist_mysql_exec failed");
    }
    (void)take_error(err);
    return NULL;
}

/* mysqlExecParams(mysql, sql, params) -> JSON string of row array */
static napi_value mysql_exec_params(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_mysql *h = require_open_mysql(env, argv[0]);
    char *sql = h ? get_text(env, argv[1]) : NULL;
    if (!sql) return NULL;
    sql_params params;
    if (!read_sql_params(env, argv[2], &params)) {
        free(sql);
        return NULL;
    }
    cJSON *rows = NULL;
    cwist_error_t err =
        cwist_mysql_exec_params(h->conn, sql, params.count, params.values, &rows);
    sql_params_free(&params);
    free(sql);
    if (!cwist_error_is_ok(&err)) {
        cJSON_Delete(rows);
        const char *detail = cwist_mysql_last_error(h->conn);
        return throw_cwist_error(
            env, err, (detail && detail[0]) ? detail : "cwist_mysql_exec_params failed");
    }
    (void)take_error(err);
    return rows_to_js_json(env, rows);
}

/* mysqlBegin(mysql) */
static napi_value mysql_begin(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_mysql *h = require_open_mysql(env, argv[0]);
    if (!h) return NULL;
    cwist_error_t err = cwist_mysql_begin(h->conn);
    if (!cwist_error_is_ok(&err)) return throw_cwist_error(env, err, "cwist_mysql_begin failed");
    (void)take_error(err);
    return NULL;
}

/* mysqlCommit(mysql) */
static napi_value mysql_commit(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_mysql *h = require_open_mysql(env, argv[0]);
    if (!h) return NULL;
    cwist_error_t err = cwist_mysql_commit(h->conn);
    if (!cwist_error_is_ok(&err)) return throw_cwist_error(env, err, "cwist_mysql_commit failed");
    (void)take_error(err);
    return NULL;
}

/* mysqlRollback(mysql) */
static napi_value mysql_rollback(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_mysql *h = require_open_mysql(env, argv[0]);
    if (!h) return NULL;
    cwist_error_t err = cwist_mysql_rollback(h->conn);
    if (!cwist_error_is_ok(&err)) {
        return throw_cwist_error(env, err, "cwist_mysql_rollback failed");
    }
    (void)take_error(err);
    return NULL;
}

/* mysqlLastError(mysql) -> string */
static napi_value mysql_last_error(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_mysql *h = get_handle(env, argv[0], &TAG_MYSQL);
    if (!h) return NULL;
    const char *msg = (!h->closed && h->conn) ? cwist_mysql_last_error(h->conn) : "";
    NAPI_OK(env, napi_create_string_utf8(env, msg ? msg : "", NAPI_AUTO_LENGTH, &out));
    return out;
}

/* mysqlPing(mysql) -> bool */
static napi_value mysql_ping(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_mysql *h = require_open_mysql(env, argv[0]);
    if (!h) return NULL;
    NAPI_OK(env, napi_get_boolean(env, cwist_mysql_ping(h->conn), &out));
    return out;
}

/* --- Module registration -------------------------------------------------- */

bool register_db(napi_env env, napi_value exports) {
    const napi_property_descriptor functions[] = {
        {"dbOpen", NULL, db_open, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbClose", NULL, db_close, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbExec", NULL, db_exec, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbExecParams", NULL, db_exec_params, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbQuery", NULL, db_query, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbQueryParams", NULL, db_query_params, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbPoolCreate", NULL, db_pool_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbPoolDestroy", NULL, db_pool_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbPoolAcquire", NULL, db_pool_acquire, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbPoolRelease", NULL, db_pool_release, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbPoolInUse", NULL, db_pool_in_use, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbPoolExec", NULL, db_pool_exec, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbPoolExecParams", NULL, db_pool_exec_params, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbPoolQuery", NULL, db_pool_query, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbPoolQueryParams", NULL, db_pool_query_params, NULL, NULL, NULL, napi_enumerable, NULL},
        {"migrateUp", NULL, migrate_up, NULL, NULL, NULL, napi_enumerable, NULL},
        {"migrateDown", NULL, migrate_down, NULL, NULL, NULL, napi_enumerable, NULL},
        {"migrateVersion", NULL, migrate_version, NULL, NULL, NULL, napi_enumerable, NULL},
        {"nukeInit", NULL, nuke_init, NULL, NULL, NULL, napi_enumerable, NULL},
        {"nukeClose", NULL, nuke_close, NULL, NULL, NULL, napi_enumerable, NULL},
        {"nukeGetDb", NULL, nuke_get_db, NULL, NULL, NULL, napi_enumerable, NULL},
        {"nukeForceDiskMode", NULL, nuke_force_disk_mode, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbCryptSeal", NULL, db_crypt_seal, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbCryptOpen", NULL, db_crypt_open, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pgConnect", NULL, pg_connect, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pgDisconnect", NULL, pg_disconnect, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pgIsConnected", NULL, pg_is_connected, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pgExec", NULL, pg_exec, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pgExecParams", NULL, pg_exec_params, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pgBegin", NULL, pg_begin, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pgCommit", NULL, pg_commit, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pgRollback", NULL, pg_rollback, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pgLastError", NULL, pg_last_error, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pgPing", NULL, pg_ping, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pgSetTimeoutMs", NULL, pg_set_timeout_ms, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mysqlConnect", NULL, mysql_connect, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mysqlDisconnect", NULL, mysql_disconnect, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mysqlIsConnected", NULL, mysql_is_connected, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mysqlExec", NULL, mysql_exec, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mysqlExecParams", NULL, mysql_exec_params, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mysqlBegin", NULL, mysql_begin, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mysqlCommit", NULL, mysql_commit, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mysqlRollback", NULL, mysql_rollback, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mysqlLastError", NULL, mysql_last_error, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mysqlPing", NULL, mysql_ping, NULL, NULL, NULL, napi_enumerable, NULL},
    };
    return define_functions(env, exports, functions, sizeof(functions) / sizeof(functions[0]));
}
