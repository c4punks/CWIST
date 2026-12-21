/**
 * @file sql.h
 * @brief Database operations wrapper (SQLite3).
 */

#ifndef __CWIST_SQL_H__
#define __CWIST_SQL_H__

#include <sqlite3.h>
#include <stddef.h>
#include <cwist/sys/err/cwist_err.h>
#include <cjson/cJSON.h>
#include <cwist/core/utils/json_heal.h>
#include <cwist/core/utils/zod.h>

/**
 * @brief Wrapper for Database Operations.
 * Currently uses SQLite3.
 */

typedef struct cwist_db {
    sqlite3 *conn;
    size_t pool_slot; /* Set by cwist_db_pool; ignored by standalone connections. */
} cwist_db;

/** @name API */

/**
 * Connect to a database (or open file).
 * path: Path to SQLite file (or ":memory:")
 * The connection gets a 5000 ms busy timeout (the same as cwist_db_pool).
 * cwist_db_exec() and cwist_db_query() do not change connection settings.
 */
cwist_error_t cwist_db_open(cwist_db **db, const char *path);

/**
 * Open a database from an in-memory SQLite image (blob), e.g. one fetched by
 * a WASM/edge host instead of a filesystem path.  The image is copied with
 * sqlite3_malloc64(), so the caller keeps ownership of @p buf.
 * @param db       Receives the handle (NULL on failure).
 * @param buf      Serialized SQLite database image.
 * @param len      Image length in bytes.
 * @param readonly Non-zero opens the image read-only (writes fail with
 *                 SQLITE_READONLY); zero allows the in-memory db to grow.
 */
cwist_error_t cwist_db_open_memory(cwist_db **db, const void *buf, size_t len, int readonly);

/**
 * Serialize the database image into a freshly allocated buffer, suitable for
 * persisting back to a blob or handing to cwist_db_open_memory().
 * Caller frees @p out with cwist_free().
 */
cwist_error_t cwist_db_serialize(cwist_db *db, void **out, size_t *out_len);
/**
 * Close database connection.
 */
void cwist_db_close(cwist_db *db);

/**
 * Execute a command (INSERT, UPDATE, DELETE, CREATE).
 * Does not return rows. Returns err_i16 = -1 when db/sql pointer is invalid.
 */
cwist_error_t cwist_db_exec(cwist_db *db, const char *sql);

/**
 * Execute a query and return results as a cJSON Array of Objects.
 * Every non-NULL column value is returned as a JSON string, whatever its
 * SQLite type; NULL becomes JSON null. Convert numbers yourself
 * (for example with strtoll()), or use the ORM, which keeps column types.
 * Example: [{"id":"1", "name":"foo", "note":null}, {"id":"2", "name":"bar", "note":null}]
 * The `result` pointer is reset to NULL on entry and left NULL on failure.
 */
cwist_error_t cwist_db_query(cwist_db *db, const char *sql, cJSON **result);

/**
 * Execute a parameterized non-query SQL statement (INSERT, UPDATE, DELETE, etc.).
 * NULL entries in @p param_values are bound with sqlite3_bind_null();
 * non-NULL entries are bound with sqlite3_bind_text(..., SQLITE_TRANSIENT).
 *
 * @param db           Open database handle.
 * @param sql          Single SQL statement with ? / ?N placeholders.
 * @param n_params     Number of bound parameters (>= 0).
 * @param param_values Array of @p n_params nullable C strings.
 * @return Tagged CWIST error; err_i16 == 0 on success.
 */
cwist_error_t cwist_db_exec_params(cwist_db *db, const char *sql, int n_params,
                                   const char *const *param_values);

/**
 * Execute a parameterized SQL query and return results as a cJSON Array of Objects.
 * Column values follow the same representation as cwist_db_query(): non-NULL values
 * become JSON strings and SQL NULL becomes JSON null.
 * The `result` pointer is reset to NULL on entry and left NULL on failure.
 *
 * @param db           Open database handle.
 * @param sql          Single SQL statement with ? / ?N placeholders.
 * @param n_params     Number of bound parameters (>= 0).
 * @param param_values Array of @p n_params nullable C strings.
 * @param result       [out] Receives cJSON array of row objects (caller deletes).
 * @return Tagged CWIST error; err_i16 == 0 on success.
 */
cwist_error_t cwist_db_query_params(cwist_db *db, const char *sql, int n_params,
                                    const char *const *param_values, cJSON **result);

/**
 * @brief Insert a (possibly broken) JSON object into a table with self-healing.
 *
 * Applies the self-healing layer to `json_str`, validates the result with the
 * Zod-like strict validator (if a schema is provided), then generates and
 * executes an INSERT SQL statement.
 *
 * Returns an error when:
 *  - the JSON cannot be healed to a confidence >= cfg->threshold
 *  - Zod validation rejects the healed object (missing required fields /
 *    wrong types)
 *  - the SQL execution fails
 *
 * @param db       Open database handle.
 * @param table    Target table name (used verbatim in the SQL).
 * @param json_str Raw (possibly malformed) JSON string.
 * @param schema   Schema used for L2 healing and strict validation (may be NULL).
 * @param heal_cfg Healing configuration (may be NULL for defaults).
 * @return         cwist_error_t; err_i16 == 0 on success.
 */
cwist_error_t cwist_db_insert_healed(cwist_db *db, const char *table, const char *json_str,
                                     const cwist_schema_t *schema,
                                     const cwist_heal_config_t *heal_cfg);

/**
 * @brief Execute a SELECT query and strictly validate each result row.
 *
 * Rows that fail Zod validation are excluded from the returned array.
 * When schema is NULL the function behaves identically to cwist_db_query().
 *
 * @param db     Open database handle.
 * @param sql    SQL SELECT statement.
 * @param result [out] cJSON array containing only conforming rows.
 * @param schema Schema to validate each row against (may be NULL).
 * @return       cwist_error_t; err_i16 == 0 on success.
 */
cwist_error_t cwist_db_query_strict(cwist_db *db, const char *sql, cJSON **result,
                                    const cwist_schema_t *schema);

#endif
