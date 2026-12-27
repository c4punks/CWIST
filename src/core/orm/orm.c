/**
 * @file orm.c
 * @brief Tiny ORM client over a framed Unix socket stream.
 *
 * This implementation never includes @c sqlite3.h.  All communication
 * with the SQL backend is serialised through a socket produced by
 * cwist_db_transfer_sqlite_to_socket().
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <cwist/core/orm/orm.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include "../utils/number_internal.h"

#include <ctype.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <stdint.h>
#include <limits.h>
#include <arpa/inet.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* ------------------------------------------------------------------------- */
/* Internal ORM handle                                                       */
/* ------------------------------------------------------------------------- */

/**
 * @brief ORM session state.
 */
struct cwist_orm {
    int sock_fd;          /**< Connected Unix socket descriptor. */
    bool auto_commit;      /**< Mirrored immediate-commit flag. */
    bool in_transaction;   /**< Explicit transaction is active on the worker. */
    cwist_orm_dialect_t dialect; /**< SQL dialect for query generation. */
};

/** @brief Global immediate-commit default. */
static _Atomic bool g_immediate_commit = false;

/* ------------------------------------------------------------------------- */
/* Framing helpers                                                           */
/* ------------------------------------------------------------------------- */

/**
 * @brief Receive exactly @p n bytes from @p fd.
 * @return 0 on success, -1 on EOF or transport error.
 */
static int orm_recv_all(int fd, void *buf, size_t n) {
    size_t total = 0;
    char *p = (char *)buf;
    while (total < n) {
        ssize_t r = recv(fd, p + total, n - total, MSG_WAITALL);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        total += (size_t)r;
    }
    return 0;
}

/**
 * @brief Send exactly @p n bytes to @p fd.
 * @return 0 on success, -1 on transport error.
 */
static int orm_send_all(int fd, const void *buf, size_t n) {
    size_t total = 0;
    const char *p = (const char *)buf;
    while (total < n) {
        ssize_t w = send(fd, p + total, n - total, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        total += (size_t)w;
    }
    return 0;
}

/**
 * @brief Send a framed SQL request and receive the framed JSON response.
 *
 * On success the caller receives a heap-allocated null-terminated JSON
 * string that must be freed with @c free().  On failure @c *out_payload
 * is set to @c NULL.
 *
 * @param orm         Active ORM session.
 * @param sql         Null-terminated SQL statement.
 * @param out_payload [out] Receives the JSON response string.
 * @return 0 on success, -1 on I/O or protocol failure.
 */
static int orm_exchange(cwist_orm_t *orm, const char *sql, char **out_payload) {
    *out_payload = NULL;
    if (!orm || orm->sock_fd < 0 || !sql) return -1;

    size_t sql_len = strlen(sql);
    if (sql_len == 0 || sql_len > UINT32_MAX - 1) return -1;

    uint32_t net_len = htonl((uint32_t)sql_len);
    if (orm_send_all(orm->sock_fd, &net_len, sizeof(net_len)) != 0) return -1;
    if (orm_send_all(orm->sock_fd, sql, sql_len) != 0) return -1;

    uint32_t net_payload = 0;
    if (orm_recv_all(orm->sock_fd, &net_payload, sizeof(net_payload)) != 0) return -1;
    uint32_t payload_len = ntohl(net_payload);
    if (payload_len > 64 * 1024 * 1024) return -1; /* sanity ceiling */

    char *payload = (char *)cwist_alloc((size_t)payload_len + 1);
    if (!payload) return -1;
    if (payload_len > 0 && orm_recv_all(orm->sock_fd, payload, payload_len) != 0) {
        cwist_free(payload);
        return -1;
    }
    payload[payload_len] = '\0';
    *out_payload = payload;
    return 0;
}

/**
 * @brief Parse the status field out of a worker JSON response.
 *
 * @param payload Response string (must be valid JSON).
 * @return The integer status code, or -1 if parsing fails.
 */
static int orm_status_value(const cJSON *status) {
    if (!cJSON_IsNumber(status)) return -1;
    double value = status->valuedouble;
    if (!cwist_number_double_is_finite(value) || trunc(value) != value || value < INT_MIN ||
        value > INT_MAX)
        return -1;
    return (int)value;
}

static int orm_parse_status(const char *payload) {
    if (!payload) return -1;
    cJSON *root = cJSON_Parse(payload);
    if (!root) return -1;
    cJSON *status = cJSON_GetObjectItemCaseSensitive(root, "status");
    int rc = orm_status_value(status);
    cJSON_Delete(root);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Lifecycle                                                                 */
/* ------------------------------------------------------------------------- */

/**
 * @brief Wrap a connected socket descriptor in an ORM session.
 *
 * Takes ownership of @p socket_fd: the descriptor is closed by
 * cwist_orm_close_socket().  The session inherits the current global
 * immediate-commit default and defaults to the SQLite dialect.
 *
 * @param socket_fd Connected socket descriptor (must be >= 0).
 * @return New ORM handle, or NULL on invalid descriptor or allocation failure.
 */
cwist_orm_t *cwist_orm_open_socket(int socket_fd) {
    if (socket_fd < 0) return NULL;
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(socket_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    cwist_orm_t *orm = (cwist_orm_t *)cwist_alloc(sizeof(*orm));
    if (!orm) return NULL;
    cwist_gc_scope_disown(orm);
    orm->sock_fd = socket_fd;
    orm->auto_commit = atomic_load_explicit(&g_immediate_commit, memory_order_acquire);
    orm->dialect = CWIST_ORM_SQLITE;
    return orm;
}

/**
 * @brief Close an ORM session and release its socket.
 *
 * Issues a best-effort ROLLBACK to discard any dangling transaction, then
 * closes the socket descriptor and frees the handle.  Safe to call with NULL.
 *
 * @param orm Session to close (may be NULL).
 */
void cwist_orm_close_socket(cwist_orm_t *orm) {
    if (!orm) return;
    if (orm->sock_fd >= 0) {
        /* Best-effort rollback of any dangling transaction. */
        char *dummy = NULL;
        (void)orm_exchange(orm, "ROLLBACK;", &dummy);
        cwist_free(dummy);
        close(orm->sock_fd);
    }
    cwist_free(orm);
}

/* ------------------------------------------------------------------------- */
/* Transaction control                                                       */
/* ------------------------------------------------------------------------- */

/**
 * @brief Set the global immediate-commit default for new ORM sessions.
 *
 * Sessions opened afterwards inherit this value; existing sessions are not
 * affected.  When enabled, INSERT/UPDATE/DELETE statements inside an explicit
 * transaction are followed by an automatic COMMIT.
 *
 * @param enable true to enable immediate commit, false to disable.
 */
void cwist_orm_immediate_commit(bool enable) {
    atomic_store_explicit(&g_immediate_commit, enable, memory_order_release);
}

/**
 * @brief Select the SQL dialect used for query generation.
 *
 * Affects identifier quoting and dialect-specific statements generated by
 * the high-level helpers.  Does nothing if @p orm is NULL.
 *
 * @param orm     Session to configure.
 * @param dialect Dialect to use (e.g. CWIST_ORM_SQLITE).
 */
void cwist_orm_use_dialect(cwist_orm_t *orm, cwist_orm_dialect_t dialect) {
    if (orm) orm->dialect = dialect;
}

/**
 * @brief Commit the current transaction.
 *
 * @param orm Active session.
 * @return CWIST_SUCCESS on success, otherwise an error code.
 */
cwist_error_t cwist_orm_commit(cwist_orm_t *orm) {
    return cwist_orm_exec(orm, "COMMIT;");
}

/**
 * @brief Roll back the current transaction.
 *
 * @param orm Active session.
 * @return CWIST_SUCCESS on success, otherwise an error code.
 */
cwist_error_t cwist_orm_rollback(cwist_orm_t *orm) {
    return cwist_orm_exec(orm, "ROLLBACK;");
}

/* ------------------------------------------------------------------------- */
/* Low-level SQL                                                             */
/* ------------------------------------------------------------------------- */

/**
 * @brief Execute a single SQL statement, discarding any result rows.
 *
 * If immediate-commit mode is enabled, an INSERT/UPDATE/DELETE statement inside
 * an explicit transaction is followed by an automatic COMMIT.
 *
 * @param orm Active session.
 * @param sql Null-terminated SQL statement.
 * @return CWIST_SUCCESS on success; CWIST_ERROR_INVALID_PARAM for NULL
 *         arguments, CWIST_ERROR_IO on transport failure, or
 *         CWIST_ERROR_PROTOCOL when the backend reports an error.
 */
static bool orm_sql_starts_with_verb(const char *sql, const char *verb) {
    size_t len = strlen(verb);
    if (strncasecmp(sql, verb, len) != 0) return false;
    unsigned char next = (unsigned char)sql[len];
    return !isalnum(next) && next != '_';
}

static int orm_maybe_auto_commit(cwist_orm_t *orm) {
    if (!orm || !orm->auto_commit || !orm->in_transaction) return CWIST_SUCCESS;
    char *commit_payload = NULL;
    if (orm_exchange(orm, "COMMIT;", &commit_payload) != 0) {
        return CWIST_ERROR_IO;
    }
    int commit_status = orm_parse_status(commit_payload);
    cwist_free(commit_payload);
    if (commit_status != 0) {
        return CWIST_ERROR_PROTOCOL;
    }
    orm->in_transaction = false;
    return CWIST_SUCCESS;
}

cwist_error_t cwist_orm_exec(cwist_orm_t *orm, const char *sql) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!orm || !sql || sql[0] == '\0') {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }

    char *payload = NULL;
    if (orm_exchange(orm, sql, &payload) != 0) {
        err.error.err_i16 = CWIST_ERROR_IO;
        return err;
    }

    int status = orm_parse_status(payload);
    cwist_free(payload);

    if (status != 0) {
        err.error.err_i16 = CWIST_ERROR_PROTOCOL;
        return err;
    }

    const char *upper = sql;
    while (*upper && *upper <= ' ') upper++;
    if (orm_sql_starts_with_verb(upper, "BEGIN")) {
        orm->in_transaction = true;
    } else if (orm_sql_starts_with_verb(upper, "COMMIT") ||
               orm_sql_starts_with_verb(upper, "ROLLBACK")) {
        orm->in_transaction = false;
    }

    /* An explicit transaction needs a final COMMIT; standalone writes are
     * already committed by SQLite and must not receive a spurious one. */
    if (orm->auto_commit && orm->in_transaction &&
        (orm_sql_starts_with_verb(upper, "INSERT") || orm_sql_starts_with_verb(upper, "UPDATE") ||
         orm_sql_starts_with_verb(upper, "DELETE"))) {
        int commit_rc = orm_maybe_auto_commit(orm);
        if (commit_rc != CWIST_SUCCESS) {
            err.error.err_i16 = (int16_t)commit_rc;
            return err;
        }
    }

    err.error.err_i16 = CWIST_SUCCESS;
    return err;
}

/**
 * @brief Execute a SELECT-style query and return the result rows.
 *
 * On success @p *result receives a cJSON array of row objects (empty array
 * if no rows) that the caller must release with cJSON_Delete().
 *
 * @param orm    Active session.
 * @param sql    Null-terminated SQL query.
 * @param result [out] Receives the rows array.
 * @return CWIST_SUCCESS on success; CWIST_ERROR_INVALID_PARAM for NULL
 *         arguments, CWIST_ERROR_IO on transport failure, or
 *         CWIST_ERROR_PROTOCOL on backend error or malformed response.
 */
cwist_error_t cwist_orm_query(cwist_orm_t *orm, const char *sql, cJSON **result) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (result) *result = NULL;
    if (!orm || !sql || sql[0] == '\0' || !result) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }

    char *payload = NULL;
    if (orm_exchange(orm, sql, &payload) != 0) {
        err.error.err_i16 = CWIST_ERROR_IO;
        return err;
    }

    cJSON *root = cJSON_Parse(payload);
    cwist_free(payload);
    if (!root) {
        err.error.err_i16 = CWIST_ERROR_PROTOCOL;
        return err;
    }

    cJSON *status = cJSON_GetObjectItemCaseSensitive(root, "status");
    if (!cJSON_IsNumber(status) || orm_status_value(status) != 0) {
        cJSON_Delete(root);
        err.error.err_i16 = CWIST_ERROR_PROTOCOL;
        return err;
    }

    cJSON *rows = cJSON_DetachItemFromObjectCaseSensitive(root, "rows");
    cJSON_Delete(root);
    if (!rows) {
        /* Guarantee an array even on empty result. */
        rows = cJSON_CreateArray();
    } else if (!cJSON_IsArray(rows)) {
        cJSON_Delete(rows);
        err.error.err_i16 = CWIST_ERROR_PROTOCOL;
        return err;
    }

    *result = rows;
    err.error.err_i16 = CWIST_SUCCESS;
    return err;
}

/* ------------------------------------------------------------------------- */
/* SQL value formatter                                                       */
/* ------------------------------------------------------------------------- */

/**
 * @brief Escape a C string for safe use inside a single-quoted SQLite literal.
 *
 * SQLite escapes a single quote by doubling it ('').
 *
 * @param src Raw input string (must not be NULL).
 * @return Heap-allocated escaped string.  Caller must free().
 */
static char *cwist_orm_escape_literal(const char *src, bool pg_escape_bs) {
    if (!src) return NULL;
    size_t len = strlen(src);
    size_t extra = pg_escape_bs ? 3 : 2; /* E'' or '' */
    if (len > SIZE_MAX - extra - 1) return NULL;
    for (size_t i = 0; i < len; i++) {
        if (src[i] == '\'' || (pg_escape_bs && src[i] == '\\')) {
            if (extra == SIZE_MAX - len - 1) return NULL;
            extra++;
        }
    }
    char *dst = (char *)cwist_alloc(len + extra + 1);
    if (!dst) return NULL;
    size_t j = 0;
    if (pg_escape_bs) dst[j++] = 'E';
    dst[j++] = '\'';
    for (size_t i = 0; i < len; i++) {
        if (src[i] == '\'' || (pg_escape_bs && src[i] == '\\')) dst[j++] = src[i];
        dst[j++] = src[i];
    }
    dst[j++] = '\'';
    dst[j] = '\0';
    return dst;
}

static char *cwist_orm_literal(const cwist_orm_t *orm, const char *src) {
    if (!src) return NULL;
    bool mysql = orm && (orm->dialect == CWIST_ORM_MYSQL || orm->dialect == CWIST_ORM_MARIADB);
    if (mysql) {
        static const char hex[] = "0123456789ABCDEF";
        size_t len = strlen(src);
        if (len > (SIZE_MAX - 4) / 2) return NULL;
        char *out = (char *)cwist_alloc(len * 2 + 4);
        if (!out) return NULL;
        out[0] = 'X';
        out[1] = '\'';
        for (size_t i = 0; i < len; i++) {
            unsigned char c = (unsigned char)src[i];
            out[2 + i * 2] = hex[c >> 4];
            out[3 + i * 2] = hex[c & 0x0f];
        }
        out[2 + len * 2] = '\'';
        out[3 + len * 2] = '\0';
        return out;
    }

    bool postgres = orm && orm->dialect == CWIST_ORM_POSTGRES;
    bool pg_escape_bs = postgres && strchr(src, '\\') != NULL;
    return cwist_orm_escape_literal(src, pg_escape_bs);
}

/**
 * @brief Quote an SQL identifier according to the active dialect.
 *
 * PostgreSQL uses double quotes, MySQL/MariaDB/SQLite use backticks.
 *
 * @param orm ORM session (determines dialect).
 * @param id  Raw identifier string.
 * @return Heap-allocated quoted identifier, or NULL on failure.
 */
static char *cwist_orm_quote_identifier(const cwist_orm_t *orm, const char *id) {
    if (!orm || !id) return NULL;
    char open_ch = '\0';
    char close_ch = '\0';
    char escape_ch = '\0';
    switch (orm->dialect) {
        case CWIST_ORM_POSTGRES:
        case CWIST_ORM_ORACLE:
            open_ch = '"';
            close_ch = '"';
            escape_ch = '"';
            break;
        case CWIST_ORM_MYSQL:
        case CWIST_ORM_MARIADB:
        case CWIST_ORM_SQLITE:
            open_ch = '`';
            close_ch = '`';
            escape_ch = '`';
            break;
        case CWIST_ORM_MSSQL:
            open_ch = '[';
            close_ch = ']';
            escape_ch = ']';
            break;
        default:
            open_ch = '"';
            close_ch = '"';
            escape_ch = '"';
            break;
    }

    size_t len = strlen(id);
    size_t extra = 0;
    for (size_t i = 0; i < len; i++) {
        if (id[i] == escape_ch) extra++;
    }
    char *out = (char *)cwist_alloc(len + extra + 3);
    if (!out) return NULL;
    size_t j = 0;
    out[j++] = open_ch;
    for (size_t i = 0; i < len; i++) {
        if (id[i] == escape_ch) out[j++] = escape_ch;
        out[j++] = id[i];
    }
    out[j++] = close_ch;
    out[j] = '\0';
    return out;
}

/**
 * @brief Convert a single cJSON node into an SQL literal fragment.
 *
 * Maps cJSON types to SQL literals (NULL, booleans as TRUE/FALSE or 1/0 by
 * dialect, numbers with round-trip precision, and text or JSON values rendered
 * by the active dialect). The returned string is heap-allocated and must be
 * freed by the caller.
 *
 * @param orm  Session (determines boolean rendering; may be NULL).
 * @param node cJSON value node (may be NULL, treated as SQL NULL).
 * @return SQL literal string, or NULL on allocation failure.
 */
static char *cwist_orm_json_to_sql_literal(const cwist_orm_t *orm, const cJSON *node) {
    if (!node) return cwist_strdup("NULL");

    if (cJSON_IsNull(node)) {
        return cwist_strdup("NULL");
    }
    if (cJSON_IsBool(node)) {
        if (orm && orm->dialect == CWIST_ORM_POSTGRES) {
            return cwist_strdup(cJSON_IsTrue(node) ? "TRUE" : "FALSE");
        }
        return cwist_strdup(cJSON_IsTrue(node) ? "1" : "0");
    }
    if (cJSON_IsNumber(node)) {
        double value = node->valuedouble;
        if (!cwist_number_double_is_finite(value)) return NULL;
        if (trunc(value) == value && (value > 9007199254740991.0 || value < -9007199254740991.0))
            return NULL;
        char buf[64];
        if (value >= -9007199254740991.0 && value <= 9007199254740991.0 && trunc(value) == value) {
            snprintf(buf, sizeof(buf), "%.0f", value);
        } else {
            snprintf(buf, sizeof(buf), "%.17g", value);
            cwist_number_use_dot(buf);
        }
        return cwist_strdup(buf);
    }
    if (cJSON_IsString(node)) {
        if (!node->valuestring) return cwist_strdup("''");
        return cwist_orm_literal(orm, node->valuestring);
    }

    /* Fallback: stringify arrays/objects as JSON text. */
    char *raw = cJSON_PrintUnformatted((cJSON *)node);
    if (!raw) return NULL;
    char *literal = cwist_orm_literal(orm, raw);
    cJSON_free(raw);
    return literal;
}

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} orm_buf_t;

static bool orm_buf_append_len(orm_buf_t *b, const char *s, size_t slen) {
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
        char *nb = (char *)cwist_realloc(b->data, new_cap);
        if (!nb) return false;
        b->data = nb;
        b->cap = new_cap;
    }
    if (slen > 0) memcpy(b->data + b->len, s, slen);
    b->len += slen;
    b->data[b->len] = '\0';
    return true;
}

static bool orm_buf_append(orm_buf_t *b, const char *s) {
    return orm_buf_append_len(b, s, strlen(s));
}

static void orm_buf_free(orm_buf_t *b) {
    cwist_free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

/* ------------------------------------------------------------------------- */
/* High-level helpers                                                        */
/* ------------------------------------------------------------------------- */

/**
 * @brief Build the core INSERT INTO ... VALUES (...) SQL fragment.
 *
 * The returned string does NOT end with a semicolon, so that callers
 * can append clauses such as RETURNING.
 *
 * @return Heap-allocated SQL string, or NULL on error.
 */
static char *orm_build_insert_sql(const cwist_orm_t *orm, const char *table, const cJSON *data) {
    if (!table || !data || !cJSON_IsObject(data)) return NULL;

    int col_count = 0;
    cJSON *item = NULL;
    cJSON_ArrayForEach(item, (cJSON *)data) col_count++;
    if (col_count == 0) return NULL;

    orm_buf_t columns = {0};
    orm_buf_t values = {0};
    char *qtable = cwist_orm_quote_identifier(orm, table);
    if (!qtable) return NULL;

    int idx = 0;
    cJSON_ArrayForEach(item, (cJSON *)data) {
        char *literal = cwist_orm_json_to_sql_literal(orm, item);
        char *qid = cwist_orm_quote_identifier(orm, item->string);
        if (!literal || !qid) {
            cwist_free(literal);
            cwist_free(qid);
            cwist_free(qtable);
            orm_buf_free(&columns);
            orm_buf_free(&values);
            return NULL;
        }

        bool ok = (idx == 0 || (orm_buf_append_len(&columns, ",", 1) &&
                                orm_buf_append_len(&values, ",", 1))) &&
                  orm_buf_append(&columns, qid) && orm_buf_append(&values, literal);
        cwist_free(literal);
        cwist_free(qid);
        if (!ok) {
            cwist_free(qtable);
            orm_buf_free(&columns);
            orm_buf_free(&values);
            return NULL;
        }
        idx++;
    }

    size_t qtable_len = strlen(qtable);
    if (qtable_len > SIZE_MAX - columns.len ||
        qtable_len + columns.len > SIZE_MAX - values.len ||
        qtable_len + columns.len + values.len > SIZE_MAX - 32) {
        cwist_free(qtable);
        orm_buf_free(&columns);
        orm_buf_free(&values);
        return NULL;
    }
    size_t sql_len = qtable_len + columns.len + values.len + 32;
    char *sql = (char *)cwist_alloc(sql_len);
    if (!sql) {
        cwist_free(qtable);
        orm_buf_free(&columns);
        orm_buf_free(&values);
        return NULL;
    }
    snprintf(sql, sql_len, "INSERT INTO %s (%s) VALUES (%s)", qtable,
             columns.data ? columns.data : "", values.data ? values.data : "");
    cwist_free(qtable);
    orm_buf_free(&columns);
    orm_buf_free(&values);
    return sql;
}

/**
 * @brief Insert a JSON object into a table.
 *
 * Column names and values are taken from the object's keys/values and
 * rendered according to the session dialect.
 *
 * @param orm   Active session.
 * @param table Table name.
 * @param data  JSON object with column names as keys.
 * @return CWIST_SUCCESS on success; CWIST_ERROR_INVALID_PARAM for NULL
 *         arguments or a non-object @p data, CWIST_ERROR_NOMEM on
 *         allocation failure, otherwise the error from cwist_orm_exec().
 */
cwist_error_t cwist_orm_insert(cwist_orm_t *orm, const char *table, const cJSON *data) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!orm || !table || !data || !cJSON_IsObject(data)) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }

    char *sql = orm_build_insert_sql(orm, table, data);
    if (!sql) {
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }

    size_t len = strlen(sql);
    char *final = (char *)cwist_realloc(sql, len + 2);
    if (!final) {
        cwist_free(sql);
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }
    final[len] = ';';
    final[len + 1] = '\0';

    err = cwist_orm_exec(orm, final);
    cwist_free(final);
    return err;
}

/**
 * @brief Update rows of a table with values from a JSON object.
 *
 * Builds UPDATE table SET key=value,... from the object's entries; an empty
 * object is rejected.  If @p where_clause is non-empty it is appended as a
 * WHERE clause (a NULL or empty clause updates all rows).
 *
 * @param orm         Active session.
 * @param table       Table name.
 * @param data        JSON object with column names as keys (must be non-empty).
 * @param where_clause Optional comparison predicate joined by AND; unsafe SQL is rejected.
 * @return CWIST_SUCCESS on success; CWIST_ERROR_INVALID_PARAM for NULL
 *         arguments or an empty object, CWIST_ERROR_NOMEM on allocation
 *         failure, otherwise the error from cwist_orm_exec().
 */
typedef struct {
    const char *cursor;
} orm_safe_sql_parser_t;

static void orm_safe_sql_space(orm_safe_sql_parser_t *parser) {
    while (*parser->cursor == ' ' || *parser->cursor == '\t' || *parser->cursor == '\n' ||
           *parser->cursor == '\r')
        parser->cursor++;
}

static bool orm_safe_sql_word(orm_safe_sql_parser_t *parser, const char *word) {
    orm_safe_sql_space(parser);
    const char *start = parser->cursor;
    size_t len = strlen(word);
    if (strncasecmp(start, word, len) != 0) return false;
    char next = start[len];
    if ((next >= 'A' && next <= 'Z') || (next >= 'a' && next <= 'z') ||
        (next >= '0' && next <= '9') || next == '_')
        return false;
    parser->cursor += len;
    return true;
}

static bool orm_safe_sql_identifier(orm_safe_sql_parser_t *parser) {
    orm_safe_sql_space(parser);
    char first = *parser->cursor;
    if (!((first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z') || first == '_'))
        return false;
    parser->cursor++;
    for (;;) {
        char c = *parser->cursor;
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_'))
            break;
        parser->cursor++;
    }
    return true;
}

static bool orm_safe_sql_number(orm_safe_sql_parser_t *parser) {
    const char *p = parser->cursor;
    if (*p == '+' || *p == '-') p++;
    if (*p < '0' || *p > '9') return false;
    while (*p >= '0' && *p <= '9') p++;
    if (*p == '.') {
        p++;
        if (*p < '0' || *p > '9') return false;
        while (*p >= '0' && *p <= '9') p++;
    }
    if (*p == 'e' || *p == 'E') {
        p++;
        if (*p == '+' || *p == '-') p++;
        if (*p < '0' || *p > '9') return false;
        while (*p >= '0' && *p <= '9') p++;
    }
    parser->cursor = p;
    return true;
}

static bool orm_safe_sql_literal(orm_safe_sql_parser_t *parser) {
    orm_safe_sql_space(parser);
    if (*parser->cursor == '\'') {
        parser->cursor++;
        for (;;) {
            char c = *parser->cursor++;
            if (c == '\0' || c == '\\' || (unsigned char)c < 0x20) return false;
            if (c != '\'') continue;
            if (*parser->cursor == '\'') {
                parser->cursor++;
                continue;
            }
            return true;
        }
    }
    if (orm_safe_sql_number(parser)) return true;
    return orm_safe_sql_word(parser, "NULL") || orm_safe_sql_word(parser, "TRUE") ||
           orm_safe_sql_word(parser, "FALSE");
}

static bool orm_safe_sql_predicate(const char *where_clause) {
    if (!where_clause || !*where_clause) return true;
    orm_safe_sql_parser_t parser = {where_clause};
    for (;;) {
        if (!orm_safe_sql_identifier(&parser)) return false;
        orm_safe_sql_space(&parser);
        if (orm_safe_sql_word(&parser, "IS")) {
            (void)orm_safe_sql_word(&parser, "NOT");
            if (!orm_safe_sql_word(&parser, "NULL")) return false;
        } else {
            static const char *const operators[] = {"<=", ">=", "!=", "<>", "=", "<", ">"};
            bool matched = false;
            for (size_t i = 0; i < sizeof(operators) / sizeof(operators[0]); i++) {
                size_t len = strlen(operators[i]);
                if (strncmp(parser.cursor, operators[i], len) == 0) {
                    parser.cursor += len;
                    matched = true;
                    break;
                }
            }
            if (!matched || !orm_safe_sql_literal(&parser)) return false;
        }
        orm_safe_sql_space(&parser);
        if (*parser.cursor == '\0') return true;
        if (!orm_safe_sql_word(&parser, "AND")) return false;
    }
}

static bool orm_safe_sql_columns(const char *columns) {
    if (!columns) return false;
    orm_safe_sql_parser_t parser = {columns};
    orm_safe_sql_space(&parser);
    if (*parser.cursor == '*') {
        parser.cursor++;
        orm_safe_sql_space(&parser);
        return *parser.cursor == '\0';
    }
    for (;;) {
        if (!orm_safe_sql_identifier(&parser)) return false;
        orm_safe_sql_space(&parser);
        if (*parser.cursor == '\0') return true;
        if (*parser.cursor++ != ',') return false;
    }
}

static bool orm_safe_sql_single_column(const char *column) {
    if (!column || !*column) return false;
    char first = column[0];
    if (!((first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z') || first == '_'))
        return false;
    for (const char *p = column + 1; *p; p++) {
        char c = *p;
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_'))
            return false;
    }
    return true;
}

cwist_error_t cwist_orm_update(cwist_orm_t *orm, const char *table, const cJSON *data,
                               const char *where_clause) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!orm || !table || !data || !cJSON_IsObject(data) ||
        !orm_safe_sql_predicate(where_clause)) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }

    orm_buf_t set_clause = {0};
    char *qtable = cwist_orm_quote_identifier(orm, table);
    if (!qtable) {
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }

    int idx = 0;
    cJSON *item = NULL;
    cJSON_ArrayForEach(item, (cJSON *)data) {
        char *literal = cwist_orm_json_to_sql_literal(orm, item);
        char *qid = cwist_orm_quote_identifier(orm, item->string);
        if (!literal || !qid) {
            cwist_free(literal);
            cwist_free(qid);
            cwist_free(qtable);
            orm_buf_free(&set_clause);
            err.error.err_i16 = CWIST_ERROR_NOMEM;
            return err;
        }
        bool ok = (idx == 0 || orm_buf_append_len(&set_clause, ",", 1)) &&
                  orm_buf_append(&set_clause, qid) &&
                  orm_buf_append_len(&set_clause, "=", 1) &&
                  orm_buf_append(&set_clause, literal);
        cwist_free(literal);
        cwist_free(qid);
        if (!ok) {
            cwist_free(qtable);
            orm_buf_free(&set_clause);
            err.error.err_i16 = CWIST_ERROR_NOMEM;
            return err;
        }
        idx++;
    }

    if (idx == 0) {
        cwist_free(qtable);
        orm_buf_free(&set_clause);
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }

    size_t qtable_len = strlen(qtable);
    size_t where_len = where_clause ? strlen(where_clause) : 0;
    if (qtable_len > SIZE_MAX - set_clause.len ||
        qtable_len + set_clause.len > SIZE_MAX - where_len ||
        qtable_len + set_clause.len + where_len > SIZE_MAX - 32) {
        cwist_free(qtable);
        orm_buf_free(&set_clause);
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }
    size_t sql_len = qtable_len + set_clause.len + 32 + where_len;
    char *sql = (char *)cwist_alloc(sql_len);
    if (!sql) {
        cwist_free(qtable);
        orm_buf_free(&set_clause);
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }

    if (where_clause && *where_clause) {
        snprintf(sql, sql_len, "UPDATE %s SET %s WHERE %s;", qtable,
                 set_clause.data ? set_clause.data : "", where_clause);
    } else {
        snprintf(sql, sql_len, "UPDATE %s SET %s;", qtable,
                 set_clause.data ? set_clause.data : "");
    }
    cwist_free(qtable);
    orm_buf_free(&set_clause);

    err = cwist_orm_exec(orm, sql);
    cwist_free(sql);
    return err;
}

/**
 * @brief Delete rows from a table.
 *
 * If @p where_clause is non-empty it is appended as a WHERE clause; a NULL
 * or empty clause deletes all rows.
 *
 * @param orm          Active session.
 * @param table        Table name.
 * @param where_clause Optional comparison predicate joined by AND; unsafe SQL is rejected.
 * @return CWIST_SUCCESS on success; CWIST_ERROR_INVALID_PARAM for NULL
 *         arguments, CWIST_ERROR_NOMEM on allocation failure, otherwise
 *         the error from cwist_orm_exec().
 */
cwist_error_t cwist_orm_delete(cwist_orm_t *orm, const char *table, const char *where_clause) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!orm || !table || !orm_safe_sql_predicate(where_clause)) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }

    char *qtable = cwist_orm_quote_identifier(orm, table);
    if (!qtable) {
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }

    size_t qtable_len = strlen(qtable);
    size_t where_len = where_clause ? strlen(where_clause) : 0;
    if (qtable_len > SIZE_MAX - where_len || qtable_len + where_len > SIZE_MAX - 32) goto fail;
    size_t sql_len = qtable_len + 32 + where_len;
    char *sql = (char *)cwist_alloc(sql_len);
    if (!sql) {
    fail:
        cwist_free(qtable);
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }

    if (where_clause && *where_clause) {
        snprintf(sql, sql_len, "DELETE FROM %s WHERE %s;", qtable, where_clause);
    } else {
        snprintf(sql, sql_len, "DELETE FROM %s;", qtable);
    }
    cwist_free(qtable);

    err = cwist_orm_exec(orm, sql);
    cwist_free(sql);
    return err;
}

/**
 * @brief Select rows from a table.
 *
 * @param orm          Active session.
 * @param table        Table name.
 * @param columns      Comma-separated identifiers or "*"; SQL expressions are rejected.
 * @param where_clause Optional comparison predicate joined by AND; unsafe SQL is rejected.
 * @param result       [out] Receives a cJSON array of row objects; caller
 *                     must release with cJSON_Delete().
 * @return CWIST_SUCCESS on success; CWIST_ERROR_INVALID_PARAM for NULL
 *         arguments, CWIST_ERROR_NOMEM on allocation failure, otherwise
 *         the error from cwist_orm_query().
 */
cwist_error_t cwist_orm_select(cwist_orm_t *orm, const char *table, const char *columns,
                               const char *where_clause, cJSON **result) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (result) *result = NULL;
    if (!orm || !table || !columns || !result || !orm_safe_sql_columns(columns) ||
        !orm_safe_sql_predicate(where_clause)) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }

    char *qtable = cwist_orm_quote_identifier(orm, table);
    if (!qtable) {
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }

    size_t columns_len = strlen(columns);
    size_t qtable_len = strlen(qtable);
    size_t where_len = where_clause ? strlen(where_clause) : 0;
    if (columns_len > SIZE_MAX - qtable_len ||
        columns_len + qtable_len > SIZE_MAX - where_len ||
        columns_len + qtable_len + where_len > SIZE_MAX - 32)
        goto fail;
    size_t sql_len = columns_len + qtable_len + 32 + where_len;
    char *sql = (char *)cwist_alloc(sql_len);
    if (!sql) {
    fail:
        cwist_free(qtable);
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }

    if (where_clause && *where_clause) {
        snprintf(sql, sql_len, "SELECT %s FROM %s WHERE %s;", columns, qtable, where_clause);
    } else {
        snprintf(sql, sql_len, "SELECT %s FROM %s;", columns, qtable);
    }
    cwist_free(qtable);

    err = cwist_orm_query(orm, sql, result);
    cwist_free(sql);
    return err;
}

/* ------------------------------------------------------------------ */
/* _Generic helpers: RETURNING INSERT                                */
/* ------------------------------------------------------------------ */

/**
 * @brief Build `INSERT ... RETURNING` (or the dialect's equivalent) for
 *        the insert_returning helpers.
 * @return malloc'd SQL the caller frees, or NULL on allocation failure.
 */
static char *orm_build_returning_sql(const cwist_orm_t *orm, const char *table, const cJSON *data,
                                     const char *returning_col) {
    char *base = orm_build_insert_sql(orm, table, data);
    if (!base) return NULL;

    char *qret = cwist_orm_quote_identifier(orm, returning_col);
    if (!qret) {
        cwist_free(base);
        return NULL;
    }

    const char *fmt;
    switch (orm->dialect) {
        case CWIST_ORM_POSTGRES:
        case CWIST_ORM_MARIADB:
        case CWIST_ORM_ORACLE: fmt = "%s RETURNING %s;"; break;
        case CWIST_ORM_MYSQL: fmt = "%s; SELECT LAST_INSERT_ID() AS %s;"; break;
        case CWIST_ORM_MSSQL: fmt = "%s; SELECT SCOPE_IDENTITY() AS %s;"; break;
        case CWIST_ORM_SQLITE:
        default: fmt = "%s; SELECT last_insert_rowid() AS %s;"; break;
    }
    /* Size from the format itself: a fixed +16 truncated the SQLite and
     * MySQL suffixes, so the INSERT ran but the SELECT never did. */
    int need = snprintf(NULL, 0, fmt, base, qret);
    char *sql = need >= 0 ? (char *)cwist_alloc((size_t)need + 1) : NULL;
    if (!sql) {
        cwist_free(base);
        cwist_free(qret);
        return NULL;
    }
    snprintf(sql, (size_t)need + 1, fmt, base, qret);
    cwist_free(base);
    cwist_free(qret);
    return sql;
}

/**
 * @brief Insert a row and return a JSON value from the new row.
 *
 * Appends a dialect-specific RETURNING clause (or an equivalent
 * last-insert-id follow-up query) to the INSERT built from @p data, then
 * extracts the @p returning_col value from the first result row. For
 * MySQL/SQLite the returned value is the last insert id, not an arbitrary
 * column.
 *
 * @param orm           Active session.
 * @param table         Table name.
 * @param data          cJSON object with the column values to insert.
 * @param returning_col Column (or alias) of the value to return.
 * @param out           [out] Receives a duplicated cJSON value; caller must
 *                      release with cJSON_Delete().
 * @return CWIST_SUCCESS on success; CWIST_ERROR_INVALID_PARAM for NULL
 *         arguments, CWIST_ERROR_NOMEM on allocation failure,
 *         CWIST_ERROR_PROTOCOL when the value is missing from the result.
 */
cwist_error_t cwist_orm_insert_returning_json(cwist_orm_t *orm, const char *table,
                                              const cJSON *data, const char *returning_col,
                                              cJSON **out) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (out) *out = NULL;
    if (!orm || !table || !data || !returning_col || !out) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }

    char *sql = orm_build_returning_sql(orm, table, data, returning_col);
    if (!sql) {
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }

    cJSON *rows = NULL;
    err = cwist_orm_query(orm, sql, &rows);
    cwist_free(sql);
    if (err.error.err_i16 != 0) {
        if (rows) cJSON_Delete(rows);
        return err;
    }

    int commit_rc = orm_maybe_auto_commit(orm);
    if (commit_rc != CWIST_SUCCESS) {
        cJSON_Delete(rows);
        err.error.err_i16 = (int16_t)commit_rc;
        return err;
    }

    cJSON *first = cJSON_GetArrayItem(rows, 0);
    if (!first) {
        cJSON_Delete(rows);
        err.error.err_i16 = CWIST_ERROR_PROTOCOL;
        return err;
    }

    cJSON *val = cJSON_GetObjectItemCaseSensitive(first, returning_col);
    if (!val) {
        cJSON_Delete(rows);
        err.error.err_i16 = CWIST_ERROR_PROTOCOL;
        return err;
    }

    *out = cJSON_Duplicate(val, 1);
    cJSON_Delete(rows);
    if (!*out) {
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }
    err.error.err_i16 = 0;
    return err;
}

static bool orm_number_to_llong(const cJSON *val, long long *out) {
    if (!cJSON_IsNumber(val) || !out) return false;
    double value = val->valuedouble;
    if (!cwist_number_double_is_finite(value) || trunc(value) != value ||
        value < -9223372036854775808.0 || value >= 9223372036854775808.0)
        return false;
    *out = (long long)value;
    return true;
}

static bool orm_number_to_int(const cJSON *val, int *out) {
    long long value;
    if (!out || !orm_number_to_llong(val, &value) || value < INT_MIN || value > INT_MAX)
        return false;
    *out = (int)value;
    return true;
}

/**
 * @brief Insert a row and return a column value as an int.
 *
 * @param orm           Active session.
 * @param table         Table name.
 * @param data          cJSON object with the column values to insert.
 * @param returning_col Column (or alias) of the value to return.
 * @param out           [out] Receives the value as an int.
 * @return CWIST_SUCCESS on success; otherwise the error from
 *         cwist_orm_insert_returning_json() or CWIST_ERROR_PROTOCOL when
 *         the returned value is not an integer in range.
 */
cwist_error_t cwist_orm_insert_returning_int(cwist_orm_t *orm, const char *table, const cJSON *data,
                                             const char *returning_col, int *out) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!out) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }
    cJSON *val = NULL;
    err = cwist_orm_insert_returning_json(orm, table, data, returning_col, &val);
    if (err.error.err_i16 != 0) return err;
    if (!orm_number_to_int(val, out)) err.error.err_i16 = CWIST_ERROR_PROTOCOL;
    cJSON_Delete(val);
    return err;
}

static bool orm_json_to_llong(const cJSON *val, long long *out) {
    if (!val || !out) return false;
    if (cJSON_IsNumber(val)) return orm_number_to_llong(val, out);
    if (cJSON_IsString(val) && val->valuestring) {
        const char *s = val->valuestring;
        size_t i = (s[0] == '-') ? 1 : 0;
        if (!s[i]) return false;
        if (s[i] == '0' && (s[i + 1] != '\0' || i == 1)) return false;
        for (size_t k = i; s[k]; k++) {
            if (s[k] < '0' || s[k] > '9') return false;
        }
        char *end = NULL;
        errno = 0;
        long long value = strtoll(s, &end, 10);
        if (errno != ERANGE && end != s && end && *end == '\0') {
            *out = value;
            return true;
        }
    }
    return false;
}

static bool orm_json_to_long(const cJSON *val, long *out) {
    long long value = 0;
    if (!out || !orm_json_to_llong(val, &value) || value < LONG_MIN || value > LONG_MAX)
        return false;
    *out = (long)value;
    return true;
}

/**
 * @brief Insert a row and return a column value as a long.
 *
 * @param orm           Active session.
 * @param table         Table name.
 * @param data          cJSON object with the column values to insert.
 * @param returning_col Column (or alias) of the value to return.
 * @param out           [out] Receives the value as a long.
 * @return CWIST_SUCCESS on success; otherwise the error from
 *         cwist_orm_insert_returning_json() or CWIST_ERROR_PROTOCOL when
 *         the returned value is not an integer in range.
 */
cwist_error_t cwist_orm_insert_returning_long(cwist_orm_t *orm, const char *table,
                                              const cJSON *data, const char *returning_col,
                                              long *out) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!out) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }
    cJSON *val = NULL;
    err = cwist_orm_insert_returning_json(orm, table, data, returning_col, &val);
    if (err.error.err_i16 != 0) return err;
    if (!orm_json_to_long(val, out)) err.error.err_i16 = CWIST_ERROR_PROTOCOL;
    cJSON_Delete(val);
    return err;
}

/**
 * @brief Insert a row and return a column value as a long long.
 *
 * @param orm           Active session.
 * @param table         Table name.
 * @param data          cJSON object with the column values to insert.
 * @param returning_col Column (or alias) of the value to return.
 * @param out           [out] Receives the value as a long long.
 * @return CWIST_SUCCESS on success; otherwise the error from
 *         cwist_orm_insert_returning_json() or CWIST_ERROR_PROTOCOL when
 *         the returned value is not an integer in range.
 */
cwist_error_t cwist_orm_insert_returning_llong(cwist_orm_t *orm, const char *table,
                                               const cJSON *data, const char *returning_col,
                                               long long *out) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!out) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }
    cJSON *val = NULL;
    err = cwist_orm_insert_returning_json(orm, table, data, returning_col, &val);
    if (err.error.err_i16 != 0) return err;
    if (!orm_json_to_llong(val, out)) err.error.err_i16 = CWIST_ERROR_PROTOCOL;
    cJSON_Delete(val);
    return err;
}

/* ------------------------------------------------------------------ */
/* _Generic helpers: SELECT single scalar                            */
/* ------------------------------------------------------------------ */

/**
 * @brief Build a dialect-appropriate single-row SELECT for the select_one helpers.
 * @return malloc'd SQL the caller frees, or NULL on allocation failure.
 */
static char *orm_build_select_one_sql(const cwist_orm_t *orm, const char *table, const char *column,
                                      const char *where_clause) {
    char *qtable = cwist_orm_quote_identifier(orm, table);
    char *qcol = cwist_orm_quote_identifier(orm, column);
    if (!qtable || !qcol) {
        cwist_free(qtable);
        cwist_free(qcol);
        return NULL;
    }

    size_t qcol_len = strlen(qcol);
    size_t qtable_len = strlen(qtable);
    size_t where_len = where_clause ? strlen(where_clause) : 0;
    if (qcol_len > SIZE_MAX - qtable_len ||
        qcol_len + qtable_len > SIZE_MAX - where_len ||
        qcol_len + qtable_len + where_len > SIZE_MAX - 64)
        goto fail;
    size_t sql_len = qcol_len + qtable_len + 64 + where_len;
    char *sql = (char *)cwist_alloc(sql_len);
    if (!sql) {
    fail:
        cwist_free(qtable);
        cwist_free(qcol);
        return NULL;
    }

    bool has_where = where_clause && *where_clause;
    switch (orm->dialect) {
        case CWIST_ORM_MSSQL:
            if (has_where) {
                snprintf(sql, sql_len, "SELECT TOP 1 %s FROM %s WHERE %s;", qcol, qtable,
                         where_clause);
            } else {
                snprintf(sql, sql_len, "SELECT TOP 1 %s FROM %s;", qcol, qtable);
            }
            break;
        case CWIST_ORM_ORACLE:
            if (has_where) {
                snprintf(sql, sql_len, "SELECT %s FROM %s WHERE %s FETCH FIRST 1 ROWS ONLY;", qcol,
                         qtable, where_clause);
            } else {
                snprintf(sql, sql_len, "SELECT %s FROM %s FETCH FIRST 1 ROWS ONLY;", qcol, qtable);
            }
            break;
        default:
            if (has_where) {
                snprintf(sql, sql_len, "SELECT %s FROM %s WHERE %s LIMIT 1;", qcol, qtable,
                         where_clause);
            } else {
                snprintf(sql, sql_len, "SELECT %s FROM %s LIMIT 1;", qcol, qtable);
            }
            break;
    }
    cwist_free(qtable);
    cwist_free(qcol);
    return sql;
}

/**
 * @brief Select a single column value from the first matching row as JSON.
 *
 * Runs a single-row SELECT query and duplicates the column value from the
 * first result row.
 *
 * @param orm          Active session.
 * @param table        Table name.
 * @param column       Column name.
 * @param where_clause Optional comparison predicate joined by AND; unsafe SQL is rejected.
 * @param out          [out] Receives a duplicated cJSON value; caller must
 *                     release with cJSON_Delete().
 * @return CWIST_SUCCESS on success; CWIST_ERROR_INVALID_PARAM for NULL
 *         arguments, CWIST_ERROR_NOMEM on allocation failure,
 *         CWIST_ERROR_PROTOCOL when no row or column value is returned.
 */
cwist_error_t cwist_orm_select_one_json(cwist_orm_t *orm, const char *table, const char *column,
                                        const char *where_clause, cJSON **out) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (out) *out = NULL;
    if (!orm || !table || !column || !out || !orm_safe_sql_single_column(column) ||
        !orm_safe_sql_predicate(where_clause)) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }

    char *sql = orm_build_select_one_sql(orm, table, column, where_clause);
    if (!sql) {
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }

    cJSON *rows = NULL;
    err = cwist_orm_query(orm, sql, &rows);
    cwist_free(sql);
    if (err.error.err_i16 != 0) {
        if (rows) cJSON_Delete(rows);
        return err;
    }

    cJSON *first = cJSON_GetArrayItem(rows, 0);
    if (!first) {
        cJSON_Delete(rows);
        err.error.err_i16 = CWIST_ERROR_PROTOCOL;
        return err;
    }

    cJSON *val = cJSON_GetObjectItemCaseSensitive(first, column);
    if (!val) {
        cJSON_Delete(rows);
        err.error.err_i16 = CWIST_ERROR_PROTOCOL;
        return err;
    }

    *out = cJSON_Duplicate(val, 1);
    cJSON_Delete(rows);
    if (!*out) {
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }
    err.error.err_i16 = 0;
    return err;
}

/**
 * @brief Select a single column value from the first matching row as an int.
 *
 * @param orm          Active session.
 * @param table        Table name.
 * @param column       Column name.
 * @param where_clause Optional comparison predicate joined by AND; unsafe SQL is rejected.
 * @param out          [out] Receives the value as an int.
 * @return CWIST_SUCCESS on success; otherwise the error from
 *         cwist_orm_select_one_json() or CWIST_ERROR_PROTOCOL when the
 *         returned value is not a number.
 */
cwist_error_t cwist_orm_select_one_int(cwist_orm_t *orm, const char *table, const char *column,
                                       const char *where_clause, int *out) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!out) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }
    cJSON *val = NULL;
    err = cwist_orm_select_one_json(orm, table, column, where_clause, &val);
    if (err.error.err_i16 != 0) return err;
    if (!orm_number_to_int(val, out)) err.error.err_i16 = CWIST_ERROR_PROTOCOL;
    cJSON_Delete(val);
    return err;
}

/**
 * @brief Select a single column value from the first matching row as a long.
 *
 * @param orm          Active session.
 * @param table        Table name.
 * @param column       Column name.
 * @param where_clause Optional comparison predicate joined by AND; unsafe SQL is rejected.
 * @param out          [out] Receives the value as a long.
 * @return CWIST_SUCCESS on success; otherwise the error from
 *         cwist_orm_select_one_json() or CWIST_ERROR_PROTOCOL when the
 *         returned value is not a number or canonical integer string.
 */
cwist_error_t cwist_orm_select_one_long(cwist_orm_t *orm, const char *table, const char *column,
                                        const char *where_clause, long *out) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!out) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }
    long long value = 0;
    err = cwist_orm_select_one_llong(orm, table, column, where_clause, &value);
    if (err.error.err_i16 == 0) {
        if (value < LONG_MIN || value > LONG_MAX) {
            err.error.err_i16 = CWIST_ERROR_PROTOCOL;
        } else {
            *out = (long)value;
        }
    }
    return err;
}

/**
 * @brief Select a single column value from the first matching row as a long long.
 *
 * @param orm          Active session.
 * @param table        Table name.
 * @param column       Column name.
 * @param where_clause Optional comparison predicate joined by AND; unsafe SQL is rejected.
 * @param out          [out] Receives the value as a long long.
 * @return CWIST_SUCCESS on success; otherwise the error from
 *         cwist_orm_select_one_json() or CWIST_ERROR_PROTOCOL when the
 *         returned value is not a number or canonical integer string.
 */
cwist_error_t cwist_orm_select_one_llong(cwist_orm_t *orm, const char *table, const char *column,
                                         const char *where_clause, long long *out) {
    cJSON *val = NULL;
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!out) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }
    err = cwist_orm_select_one_json(orm, table, column, where_clause, &val);
    if (err.error.err_i16 != 0) return err;
    if (cJSON_IsNumber(val)) {
        if (!orm_number_to_llong(val, out)) err.error.err_i16 = CWIST_ERROR_PROTOCOL;
    } else if (cJSON_IsString(val) && val->valuestring) {
        char *end = NULL;
        errno = 0;
        long long value = strtoll(val->valuestring, &end, 10);
        if (errno != ERANGE && end != val->valuestring && end && *end == '\0') {
            if (out) *out = value;
        } else {
            err.error.err_i16 = CWIST_ERROR_PROTOCOL;
        }
    } else {
        err.error.err_i16 = CWIST_ERROR_PROTOCOL;
    }
    cJSON_Delete(val);
    return err;
}

/**
 * @brief Select a single column value from the first matching row as a double.
 *
 * @param orm          Active session.
 * @param table        Table name.
 * @param column       Column name.
 * @param where_clause Optional comparison predicate joined by AND; unsafe SQL is rejected.
 * @param out          [out] Receives the value as a double.
 * @return CWIST_SUCCESS on success; otherwise the error from
 *         cwist_orm_select_one_json() or CWIST_ERROR_PROTOCOL when the
 *         returned value is not a number.
 */
cwist_error_t cwist_orm_select_one_double(cwist_orm_t *orm, const char *table, const char *column,
                                          const char *where_clause, double *out) {
    cJSON *val = NULL;
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!out) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }
    err = cwist_orm_select_one_json(orm, table, column, where_clause, &val);
    if (err.error.err_i16 != 0) return err;
    if (cJSON_IsNumber(val)) {
        *out = val->valuedouble;
    } else {
        err.error.err_i16 = CWIST_ERROR_PROTOCOL;
    }
    cJSON_Delete(val);
    return err;
}

/**
 * @brief Select a single column value from the first matching row as a string.
 *
 * @param orm          Active session.
 * @param table        Table name.
 * @param column       Column name.
 * @param where_clause Optional comparison predicate joined by AND; unsafe SQL is rejected.
 * @param out          [out] Receives a heap-allocated copy of the string;
 *                     caller must release with free().
 * @return CWIST_SUCCESS on success; otherwise the error from
 *         cwist_orm_select_one_json(), CWIST_ERROR_PROTOCOL when the
 *         returned value is not a string, or CWIST_ERROR_NOMEM when the
 *         string copy cannot be allocated.
 */
cwist_error_t cwist_orm_select_one_string(cwist_orm_t *orm, const char *table, const char *column,
                                          const char *where_clause, char **out) {
    cJSON *val = NULL;
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!out) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }
    *out = NULL;
    err = cwist_orm_select_one_json(orm, table, column, where_clause, &val);
    if (err.error.err_i16 != 0) return err;
    if (cJSON_IsString(val)) {
        *out = cwist_strdup(val->valuestring);
        if (!*out) err.error.err_i16 = CWIST_ERROR_NOMEM;
    } else {
        err.error.err_i16 = CWIST_ERROR_PROTOCOL;
    }
    cJSON_Delete(val);
    return err;
}

/* ------------------------------------------------------------------ */
/* Exact 64-bit integers (#354)                                        */
/* ------------------------------------------------------------------ */

/* The typed helpers above read values through cJSON numbers, which are
 * doubles. The worker sends canonical integers as raw JSON digits, so the
 * exact path takes them from the response text instead: cJSON validates the
 * response, then a small scanner finds the same cell in the raw text. */

static const char *orm_json_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}

/** @brief Skip a JSON string starting at its opening quote; NULL if unterminated. */
static const char *orm_json_skip_string(const char *p) {
    for (p++; *p && *p != '"'; p++) {
        if (*p == '\\' && !*++p) return NULL;
    }
    return *p == '"' ? p + 1 : NULL;
}

/** @brief Skip one JSON value; NULL if it is malformed. */
static const char *orm_json_skip_value(const char *p) {
    p = orm_json_ws(p);
    if (*p == '"') return orm_json_skip_string(p);
    if (*p == '{' || *p == '[') {
        int depth = 0;
        while (*p) {
            if (*p == '"') {
                p = orm_json_skip_string(p);
                if (!p) return NULL;
                continue;
            }
            if (*p == '{' || *p == '[') {
                depth++;
            } else if (*p == '}' || *p == ']') {
                if (--depth == 0) return p + 1;
            }
            p++;
        }
        return NULL;
    }
    const char *start = p;
    while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\t' && *p != '\n' &&
           *p != '\r')
        p++;
    return p > start ? p : NULL;
}

/**
 * @brief Find @p key in the JSON object at @p p and return its value.
 *
 * Keys are compared as written. A key containing an escape sequence never
 * matches, so a column name with a quote, backslash or control character is
 * not reachable through this path.
 * @return Start of the value, or NULL when absent or malformed.
 */
static const char *orm_json_object_get(const char *p, const char *key) {
    size_t key_len = strlen(key);
    p = orm_json_ws(p);
    if (*p != '{') return NULL;
    p = orm_json_ws(p + 1);
    while (*p == '"') {
        const char *ks = p;
        const char *ke = orm_json_skip_string(p);
        if (!ke) return NULL;
        p = orm_json_ws(ke);
        if (*p != ':') return NULL;
        p = orm_json_ws(p + 1);
        size_t n = (size_t)(ke - ks - 2);
        if (n == key_len && !memchr(ks + 1, '\\', n) && memcmp(ks + 1, key, n) == 0) return p;
        p = orm_json_skip_value(p);
        if (!p) return NULL;
        p = orm_json_ws(p);
        if (*p != ',') return NULL;
        p = orm_json_ws(p + 1);
    }
    return NULL;
}

/**
 * @brief Parse a JSON integer, or a string holding canonical integer text,
 *        into an int64_t without going through a double.
 * @return true when the token is canonical (optional '-', digits, no leading
 *         zero, not "-0") and fits in int64_t.
 */
static bool orm_parse_exact_i64(const char *p, int64_t *out) {
    const char *s = p;
    const char *e;
    if (*p == '"') {
        e = orm_json_skip_string(p);
        if (!e) return false;
        s = p + 1;
        e--; /* closing quote */
    } else {
        e = orm_json_skip_value(p);
        if (!e) return false;
    }
    size_t n = (size_t)(e - s);
    size_t i = (n > 0 && s[0] == '-') ? 1 : 0;
    if (i >= n || n > 20) return false;
    if (s[i] == '0' && (n - i > 1 || i == 1)) return false;
    for (size_t k = i; k < n; k++) {
        if (s[k] < '0' || s[k] > '9') return false;
    }
    char buf[24];
    memcpy(buf, s, n);
    buf[n] = '\0';
    errno = 0;
    long long v = strtoll(buf, NULL, 10);
    if (errno == ERANGE) return false;
    *out = (int64_t)v;
    return true;
}

/**
 * @brief Run @p sql and read column @p key of the first row exactly.
 * @return CWIST_SUCCESS, CWIST_ERROR_IO or CWIST_ERROR_PROTOCOL (see
 *         cwist_orm_select_one_i64()).
 */
static cwist_error_t orm_query_first_i64(cwist_orm_t *orm, const char *sql, const char *key,
                                         int64_t *out) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    char *payload = NULL;
    if (orm_exchange(orm, sql, &payload) != 0) {
        err.error.err_i16 = CWIST_ERROR_IO;
        return err;
    }

    /* cJSON checks the status and that the cell is a number or a string. */
    err.error.err_i16 = CWIST_ERROR_PROTOCOL;
    cJSON *root = cJSON_Parse(payload);
    cJSON *status = cJSON_GetObjectItemCaseSensitive(root, "status");
    cJSON *first = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(root, "rows"), 0);
    cJSON *val = cJSON_GetObjectItemCaseSensitive(first, key);
    bool shape_ok = cJSON_IsNumber(status) && orm_status_value(status) == 0 &&
                    (cJSON_IsNumber(val) || cJSON_IsString(val));
    cJSON_Delete(root);

    if (shape_ok) {
        const char *rows = orm_json_object_get(payload, "rows");
        const char *row = rows && *rows == '[' ? orm_json_ws(rows + 1) : NULL;
        const char *cell = row ? orm_json_object_get(row, key) : NULL;
        int64_t v;
        if (cell && orm_parse_exact_i64(cell, &v)) {
            *out = v;
            err.error.err_i16 = CWIST_SUCCESS;
        }
    }
    cwist_free(payload);
    return err;
}

cwist_error_t cwist_orm_select_one_i64(cwist_orm_t *orm, const char *table, const char *column,
                                       const char *where_clause, int64_t *out) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!orm || !table || !column || !out || !orm_safe_sql_single_column(column) ||
        !orm_safe_sql_predicate(where_clause)) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }
    char *sql = orm_build_select_one_sql(orm, table, column, where_clause);
    if (!sql) {
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }
    err = orm_query_first_i64(orm, sql, column, out);
    cwist_free(sql);
    return err;
}

cwist_error_t cwist_orm_insert_returning_i64(cwist_orm_t *orm, const char *table, const cJSON *data,
                                             const char *returning_col, int64_t *out) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!orm || !table || !data || !returning_col || !out) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }
    char *sql = orm_build_returning_sql(orm, table, data, returning_col);
    if (!sql) {
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }
    int64_t val = 0;
    err = orm_query_first_i64(orm, sql, returning_col, &val);
    cwist_free(sql);
    if (err.error.err_i16 != CWIST_SUCCESS) return err;
    int commit_rc = orm_maybe_auto_commit(orm);
    if (commit_rc != CWIST_SUCCESS) {
        err.error.err_i16 = (int16_t)commit_rc;
        return err;
    }
    *out = val;
    return err;
}

/* ------------------------------------------------------------------ */
/* Column-typed result sets (#354)                                     */
/* ------------------------------------------------------------------ */

/**
 * @brief Decode one base64 character; -1 when it is not in the alphabet.
 */
static int orm_b64_value(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/**
 * @brief Base64-decode a worker BLOB cell into a new buffer.
 * @return Heap buffer (NULL when the decoded length is 0), or NULL with
 *         *out_len == SIZE_MAX when the input is not valid base64.
 */
static unsigned char *orm_b64_decode(const char *in, size_t *out_len) {
    size_t n = strlen(in);
    if (n % 4 != 0) {
        *out_len = SIZE_MAX;
        return NULL;
    }
    size_t pad = 0;
    if (n > 0 && in[n - 1] == '=') pad++;
    if (n > 1 && in[n - 2] == '=') pad++;
    size_t cap = n / 4 * 3 - pad;
    unsigned char *out = (unsigned char *)cwist_alloc(cap ? cap : 1);
    if (!out) {
        *out_len = SIZE_MAX;
        return NULL;
    }
    size_t o = 0;
    for (size_t i = 0; i < n; i += 4) {
        int v[4];
        int chars = 3;
        for (int k = 0; k < 4; k++) {
            char c = in[i + k];
            if (c == '=') {
                if (i + 4 != n || k < 2 || (k == 2 && in[i + 3] != '=')) {
                    cwist_free(out);
                    *out_len = SIZE_MAX;
                    return NULL;
                }
                v[k] = 0;
                chars--;
            } else {
                v[k] = orm_b64_value((unsigned char)c);
                if (v[k] < 0) {
                    cwist_free(out);
                    *out_len = SIZE_MAX;
                    return NULL;
                }
            }
        }
        if (i + 4 == n &&
            ((chars == 1 && (v[1] & 0x0f) != 0) || (chars == 2 && (v[2] & 0x03) != 0))) {
            cwist_free(out);
            *out_len = SIZE_MAX;
            return NULL;
        }
        unsigned triple = ((unsigned)v[0] << 18) | ((unsigned)v[1] << 12) | ((unsigned)v[2] << 6) |
                          (unsigned)v[3];
        if (o < cap) out[o++] = (unsigned char)(triple >> 16);
        if (o < cap) out[o++] = (unsigned char)(triple >> 8);
        if (o < cap) out[o++] = (unsigned char)triple;
    }
    *out_len = cap;
    return out;
}

/**
 * @brief Materialize one typed cell into a cwist_orm_value_t.
 *
 * INTEGER digits are parsed with strtoll (no double round-trip, so values
 * above 2^53 stay exact); anything but canonical integer text that fits
 * int64_t is a protocol error.  Ownership of text/blob moves to @p v.
 * @return CWIST_SUCCESS or CWIST_ERROR_PROTOCOL / CWIST_ERROR_NOMEM.
 */
static int orm_fill_typed_cell(cwist_orm_value_t *v, const cJSON *cell) {
    const cJSON *tag = cJSON_GetObjectItemCaseSensitive(cell, "t");
    if (!cJSON_IsString(tag) || !tag->valuestring) return CWIST_ERROR_PROTOCOL;
    const char *t = tag->valuestring;
    const cJSON *payload = cJSON_GetObjectItemCaseSensitive(cell, "v");

    if (strcmp(t, "null") == 0) {
        v->type = CWIST_ORM_TYPE_NULL;
        return CWIST_SUCCESS;
    }
    if (strcmp(t, "int") == 0) {
        if (!cJSON_IsString(payload) || !payload->valuestring) return CWIST_ERROR_PROTOCOL;
        const char *s = payload->valuestring;
        if (!*s) return CWIST_ERROR_PROTOCOL;
        const char *digits = s[0] == '-' ? s + 1 : s;
        if (!*digits || (digits[0] == '0' && digits[1] != '\0')) return CWIST_ERROR_PROTOCOL;
        for (const char *p = digits; *p; p++)
            if (*p < '0' || *p > '9') return CWIST_ERROR_PROTOCOL;
        errno = 0;
        char *endptr = NULL;
        long long val = strtoll(s, &endptr, 10);
        if (errno == ERANGE || !endptr || *endptr != '\0') return CWIST_ERROR_PROTOCOL;
        v->type = CWIST_ORM_TYPE_INTEGER;
        v->i64 = (int64_t)val;
        return CWIST_SUCCESS;
    }
    if (strcmp(t, "real") == 0) {
        if (cJSON_IsNumber(payload)) {
            v->type = CWIST_ORM_TYPE_REAL;
            v->real = payload->valuedouble;
            return CWIST_SUCCESS;
        }
        if (cJSON_IsString(payload) && payload->valuestring) {
            if (strcmp(payload->valuestring, "Inf") == 0) {
                v->type = CWIST_ORM_TYPE_REAL;
                v->real = INFINITY;
                return CWIST_SUCCESS;
            }
            if (strcmp(payload->valuestring, "-Inf") == 0) {
                v->type = CWIST_ORM_TYPE_REAL;
                v->real = -INFINITY;
                return CWIST_SUCCESS;
            }
            if (strcmp(payload->valuestring, "NaN") == 0) {
                v->type = CWIST_ORM_TYPE_REAL;
                v->real = NAN;
                return CWIST_SUCCESS;
            }
        }
        return CWIST_ERROR_PROTOCOL;
    }
    if (strcmp(t, "text") == 0) {
        if (!cJSON_IsString(payload) || !payload->valuestring) return CWIST_ERROR_PROTOCOL;
        v->type = CWIST_ORM_TYPE_TEXT;
        v->text = cwist_strdup(payload->valuestring);
        return v->text ? CWIST_SUCCESS : CWIST_ERROR_NOMEM;
    }
    if (strcmp(t, "blob") == 0) {
        if (!cJSON_IsString(payload) || !payload->valuestring) return CWIST_ERROR_PROTOCOL;
        size_t len = 0;
        unsigned char *bytes = orm_b64_decode(payload->valuestring, &len);
        if (len == SIZE_MAX) return CWIST_ERROR_PROTOCOL;
        v->type = CWIST_ORM_TYPE_BLOB;
        if (len) {
            cwist_gc_scope_disown(bytes);
            v->blob = bytes;
        } else {
            v->blob = NULL;
            cwist_free(bytes);
        }
        v->blob_len = len;
        return CWIST_SUCCESS;
    }
    return CWIST_ERROR_PROTOCOL;
}

/**
 * @brief Execute a SELECT-style query and return column-typed rows.
 *
 * Reads the worker's "typed" payload, which types every cell from its
 * SQLite storage class: INTEGER as exact int64 digits, REAL as a double,
 * TEXT as a string, BLOB as decoded bytes with its length, and NULL as a
 * distinct type.  On success @p *result receives a heap-allocated result
 * set the caller releases with cwist_orm_result_free().
 *
 * @param orm    Active session.
 * @param sql    Null-terminated SQL query.
 * @param result [out] Receives the result set, or NULL on failure.
 * @return CWIST_SUCCESS on success; CWIST_ERROR_INVALID_PARAM for NULL
 *         arguments, CWIST_ERROR_IO on transport failure, or
 *         CWIST_ERROR_PROTOCOL on a backend error or a malformed typed
 *         payload.
 */
cwist_error_t cwist_orm_query_typed(cwist_orm_t *orm, const char *sql,
                                    cwist_orm_result_t **result) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (result) *result = NULL;
    if (!orm || !sql || sql[0] == '\0' || !result) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }

    char *payload = NULL;
    if (orm_exchange(orm, sql, &payload) != 0) {
        err.error.err_i16 = CWIST_ERROR_IO;
        return err;
    }

    err.error.err_i16 = CWIST_ERROR_PROTOCOL;
    cJSON *root = cJSON_Parse(payload);
    cwist_free(payload);
    if (!root) return err;

    cwist_orm_result_t *res = NULL;

    cJSON *status = cJSON_GetObjectItemCaseSensitive(root, "status");
    if (!cJSON_IsNumber(status) || orm_status_value(status) != 0) goto done;

    cJSON *typed = cJSON_GetObjectItemCaseSensitive(root, "typed");
    cJSON *columns = cJSON_GetObjectItemCaseSensitive(typed, "columns");
    cJSON *trows = cJSON_GetObjectItemCaseSensitive(typed, "rows");
    if (!cJSON_IsArray(columns) || !cJSON_IsArray(trows)) goto done;

    res = (cwist_orm_result_t *)cwist_alloc(sizeof(*res));
    if (!res) {
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        goto done;
    }
    cwist_gc_scope_disown(res);

    res->column_count = (size_t)cJSON_GetArraySize(columns);
    res->row_count = (size_t)cJSON_GetArraySize(trows);

    res->columns = (char **)cwist_alloc_array(res->column_count ? res->column_count : 1, sizeof(char *));
    if (!res->columns) {
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        goto fail;
    }
    cwist_gc_scope_disown(res->columns);
    size_t i = 0;
    cJSON *name = NULL;
    cJSON_ArrayForEach(name, columns) {
        if (i >= res->column_count || !cJSON_IsString(name) || !name->valuestring) goto fail;
        res->columns[i] = cwist_strdup(name->valuestring);
        if (!res->columns[i]) {
            err.error.err_i16 = CWIST_ERROR_NOMEM;
            goto fail;
        }
        i++;
    }

    if (res->row_count > 0) {
        if (res->column_count == 0 ||
            res->row_count > SIZE_MAX / res->column_count / sizeof(cwist_orm_value_t))
            goto fail;
        res->cells = (cwist_orm_value_t *)cwist_alloc_array(res->row_count * res->column_count,
                                                            sizeof(cwist_orm_value_t));
        if (!res->cells) {
            err.error.err_i16 = CWIST_ERROR_NOMEM;
            goto fail;
        }
        cwist_gc_scope_disown(res->cells);
    }

    size_t idx = 0;
    cJSON *trow = NULL;
    cJSON_ArrayForEach(trow, trows) {
        if (!cJSON_IsArray(trow) || (size_t)cJSON_GetArraySize(trow) != res->column_count)
            goto fail;
        cJSON *tcell = NULL;
        cJSON_ArrayForEach(tcell, trow) {
            int rc = orm_fill_typed_cell(&res->cells[idx++], tcell);
            if (rc != CWIST_SUCCESS) {
                err.error.err_i16 = rc;
                goto fail;
            }
        }
    }

    *result = res;
    err.error.err_i16 = CWIST_SUCCESS;
    goto done;

fail:
    cwist_orm_result_free(res);
done:
    cJSON_Delete(root);
    return err;
}

/**
 * @brief Release a result set from cwist_orm_query_typed().
 *
 * Frees the column names, every owned cell payload, and the structure
 * itself.  Safe to call with NULL.
 *
 * @param result Result set to free.
 */
void cwist_orm_result_free(cwist_orm_result_t *result) {
    if (!result) return;
    if (result->cells) {
        size_t total = result->row_count * result->column_count;
        for (size_t i = 0; i < total; i++) {
            cwist_free(result->cells[i].text);
            cwist_free(result->cells[i].blob);
        }
    }
    if (result->columns) {
        for (size_t i = 0; i < result->column_count; i++) cwist_free(result->columns[i]);
    }
    cwist_free(result->columns);
    cwist_free(result->cells);
    cwist_free(result);
}

size_t cwist_orm_result_column_index(const cwist_orm_result_t *result, const char *column) {
    if (!result || !column) return result ? result->column_count : 0;
    for (size_t i = 0; i < result->column_count; i++) {
        if (result->columns[i] && strcmp(result->columns[i], column) == 0) return i;
    }
    return result->column_count;
}

const cwist_orm_value_t *cwist_orm_result_cell(const cwist_orm_result_t *result, size_t row,
                                               size_t column) {
    if (!result || !result->cells || row >= result->row_count || column >= result->column_count)
        return NULL;
    return &result->cells[row * result->column_count + column];
}
