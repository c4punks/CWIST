# ORM API

*Headers:* `<cwist/core/orm/orm.h>`, `<cwist/core/orm/orm_socket.h>`

Socket-backed ORM layer that communicates with a SQL backend over a Unix domain socket without requiring callers to include `<sqlite3.h>`.

Values in `cJSON` data objects are escaped and table/column identifiers are quoted. High-level `WHERE` clauses accept comparisons joined by `AND` only; `OR`, SQL comments, subqueries, and stacked statements are rejected. `SELECT` column lists accept identifiers and commas only. Raw SQL passed to `cwist_orm_exec()` and `cwist_orm_query()` is sent verbatim and must not be constructed from untrusted input.

## Types and Enums

### `cwist_orm_t`
```c
typedef struct cwist_orm cwist_orm_t;
```
Opaque ORM session handle owning the underlying SQL socket.

### `cwist_orm_dialect_t`
```c
typedef enum cwist_orm_dialect {
    CWIST_ORM_SQLITE,
    CWIST_ORM_POSTGRES,
    CWIST_ORM_MYSQL,
    CWIST_ORM_MARIADB,
    CWIST_ORM_ORACLE,
    CWIST_ORM_MSSQL,
} cwist_orm_dialect_t;
```
SQL dialect used by high-level helpers for identifier quoting, boolean literals, and `RETURNING` handling. Defaults to `CWIST_ORM_SQLITE`.

### `cwist_orm_value_type_t`
```c
typedef enum cwist_orm_value_type {
    CWIST_ORM_TYPE_NULL = 0,
    CWIST_ORM_TYPE_INTEGER,
    CWIST_ORM_TYPE_REAL,
    CWIST_ORM_TYPE_TEXT,
    CWIST_ORM_TYPE_BLOB,
} cwist_orm_value_type_t;
```
Storage class of a cell returned by `cwist_orm_query_typed()`, matching SQLite column storage classes (`sqlite3_column_type()`).

### `cwist_orm_value_t`
```c
typedef struct cwist_orm_value {
    cwist_orm_value_type_t type;
    int64_t       i64;
    double        real;
    char         *text;
    unsigned char *blob;
    size_t        blob_len;
} cwist_orm_value_t;
```
Single cell in a typed result set. Exactly one payload field is active for a given `type`: `i64` for `CWIST_ORM_TYPE_INTEGER` (exact above `2^53`), `real` for `CWIST_ORM_TYPE_REAL`, `text` for `CWIST_ORM_TYPE_TEXT` (never `NULL`), and `(blob, blob_len)` for `CWIST_ORM_TYPE_BLOB` (`blob` is `NULL` when empty). Owned by the parent `cwist_orm_result_t`.

### `cwist_orm_result_t`
```c
typedef struct cwist_orm_result {
    size_t              column_count;
    size_t              row_count;
    char              **columns;
    cwist_orm_value_t  *cells;
} cwist_orm_result_t;
```
Row-major typed result set where cell `(row, column)` is at `cells[row * column_count + column]`. Release with `cwist_orm_result_free()`.

## Socket Transport

### `cwist_db_transfer_sqlite_to_socket`
```c
int cwist_db_transfer_sqlite_to_socket(const char *path);
```
Opens a SQLite database at `path` (or `":memory:"`) behind an `AF_UNIX` socket pair backed by a detached worker thread. Both ends are created close-on-exec. Returns the caller socket file descriptor, or `-1` with `errno` set on failure. Treat the descriptor as full database access and do not pass it to untrusted processes.

### `cwist_orm_socketpair_cloexec`
```c
int cwist_orm_socketpair_cloexec(int domain, int type, int protocol, int sv[2]);
```
Creates a socket pair with `FD_CLOEXEC` set atomically where supported (falling back to `fcntl` otherwise). Returns `0` on success or `-1` on error.

## Lifecycle and Transactions

### `cwist_orm_open_socket`
```c
cwist_orm_t *cwist_orm_open_socket(int socket_fd);
```
Creates an ORM session taking ownership of `socket_fd`. Returns `NULL` on allocation failure.

### `cwist_orm_close_socket`
```c
void cwist_orm_close_socket(cwist_orm_t *orm);
```
Rolls back any open transaction, closes the underlying socket, and frees the session handle.

### `cwist_orm_immediate_commit`
```c
void cwist_orm_immediate_commit(bool enable);
```
Enables or disables automatic commit mode. Disabled by default; when enabled, `cwist_orm_insert()`, `cwist_orm_update()`, `cwist_orm_delete()`, and write statements in `cwist_orm_exec()` automatically append a `COMMIT`.

### `cwist_orm_use_dialect`
```c
void cwist_orm_use_dialect(cwist_orm_t *orm, cwist_orm_dialect_t dialect);
```
Sets the SQL dialect used when generating queries for `orm`.

### `cwist_orm_commit`
```c
cwist_error_t cwist_orm_commit(cwist_orm_t *orm);
```
Sends `COMMIT` to the backend worker. Returns `err_i16 == 0` on success, `CWIST_ERROR_INVALID_PARAM` when `orm` is `NULL`, `CWIST_ERROR_IO` on transport failure, or `CWIST_ERROR_PROTOCOL` if no transaction is open.

### `cwist_orm_rollback`
```c
cwist_error_t cwist_orm_rollback(cwist_orm_t *orm);
```
Sends `ROLLBACK` to the backend worker. Returns the same error codes as `cwist_orm_commit()`.

## Low-Level SQL

### `cwist_orm_exec`
```c
cwist_error_t cwist_orm_exec(cwist_orm_t *orm, const char *sql);
```
Executes a non-query SQL statement (`CREATE`, `INSERT`, `UPDATE`, `DELETE`, `BEGIN`, `COMMIT`, `ROLLBACK`, etc.). Returns `err_i16 == 0` on success or a negative error code (`CWIST_ERROR_IO`, `CWIST_ERROR_PROTOCOL`, etc.).

### `cwist_orm_query`
```c
cwist_error_t cwist_orm_query(cwist_orm_t *orm, const char *sql, cJSON **result);
```
Executes a `SELECT` query and populates `*result` with a `cJSON` array of row objects (caller frees with `cJSON_Delete()`). On failure `*result` is set to `NULL`. Uses legacy text-based typing where canonical integer text becomes a JSON number; use `cwist_orm_query_typed()` when exact SQLite column storage classes are required.

## High-Level CRUD Helpers

### `cwist_orm_insert`
```c
cwist_error_t cwist_orm_insert(cwist_orm_t *orm, const char *table, const cJSON *data);
```
Builds and executes an `INSERT` statement from a `cJSON` object `data`. Nested objects and arrays are serialized with `cJSON_PrintUnformatted()`.

### `cwist_orm_update`
```c
cwist_error_t cwist_orm_update(cwist_orm_t *orm, const char *table, const cJSON *data,
                               const char *where_clause);
```
Builds and executes an `UPDATE` statement from `data`. `where_clause` omits the `WHERE` keyword and may be `NULL` to update all rows.

### `cwist_orm_delete`
```c
cwist_error_t cwist_orm_delete(cwist_orm_t *orm, const char *table, const char *where_clause);
```
Deletes rows from `table` matching `where_clause` (without the `WHERE` keyword), or all rows when `where_clause` is `NULL`.

### `cwist_orm_select`
```c
cwist_error_t cwist_orm_select(cwist_orm_t *orm, const char *table, const char *columns,
                               const char *where_clause, cJSON **result);
```
Executes `SELECT columns FROM table [WHERE where_clause]` and returns a `cJSON` array in `*result`.

## INSERT with RETURNING

### `cwist_orm_insert_r`
```c
#define cwist_orm_insert_r(orm, table, data, returning_col, out) ...
```
C11 `_Generic` macro dispatching to one of the typed `RETURNING` insert functions based on the type of `out` (`int *`, `long *`, `long long *`, or `cJSON **`).

### Typed `RETURNING` Functions
```c
cwist_error_t cwist_orm_insert_returning_json(cwist_orm_t *orm, const char *table,
                                              const cJSON *data, const char *returning_col,
                                              cJSON **out);
cwist_error_t cwist_orm_insert_returning_int(cwist_orm_t *orm, const char *table, const cJSON *data,
                                             const char *returning_col, int *out);
cwist_error_t cwist_orm_insert_returning_long(cwist_orm_t *orm, const char *table,
                                              const cJSON *data, const char *returning_col,
                                              long *out);
cwist_error_t cwist_orm_insert_returning_llong(cwist_orm_t *orm, const char *table,
                                               const cJSON *data, const char *returning_col,
                                               long long *out);
cwist_error_t cwist_orm_insert_returning_i64(cwist_orm_t *orm, const char *table,
                                             const cJSON *data, const char *returning_col,
                                             int64_t *out);
```
`returning_col` names a single column and is quoted as an identifier (`*` and column lists are not accepted). On PostgreSQL, MariaDB, and Oracle a `RETURNING col` clause is used; on SQLite, MySQL, and MSSQL the insert is followed by a last-insert-id query. `cwist_orm_insert_returning_i64()` reads integer digits directly without going through a `double`, preserving full 64-bit precision above `2^53`. With `cwist_orm_insert_returning_json()`, `*out` receives the single returned `cJSON` value (caller frees with `cJSON_Delete()`).

## Single-Scalar SELECT

### `cwist_orm_select_one`
```c
#define cwist_orm_select_one(orm, table, column, where, out) ...
```
C11 `_Generic` macro executing `SELECT column FROM table [WHERE where] LIMIT 1` and writing the first cell into `out` (`int *`, `long *`, `long long *`, `double *`, `char **`, or `cJSON **`). Callers must free `char *` or `cJSON *` outputs.

### Typed Single-Scalar Functions
```c
cwist_error_t cwist_orm_select_one_json(cwist_orm_t *orm, const char *table, const char *column,
                                        const char *where_clause, cJSON **out);
cwist_error_t cwist_orm_select_one_int(cwist_orm_t *orm, const char *table, const char *column,
                                       const char *where_clause, int *out);
cwist_error_t cwist_orm_select_one_long(cwist_orm_t *orm, const char *table, const char *column,
                                        const char *where_clause, long *out);
cwist_error_t cwist_orm_select_one_llong(cwist_orm_t *orm, const char *table, const char *column,
                                         const char *where_clause, long long *out);
cwist_error_t cwist_orm_select_one_double(cwist_orm_t *orm, const char *table, const char *column,
                                          const char *where_clause, double *out);
cwist_error_t cwist_orm_select_one_string(cwist_orm_t *orm, const char *table, const char *column,
                                          const char *where_clause, char **out);
cwist_error_t cwist_orm_select_one_i64(cwist_orm_t *orm, const char *table, const char *column,
                                       const char *where_clause, int64_t *out);
```
`cwist_orm_select_one_i64()` parses integer digits directly into `int64_t` to preserve precision above `2^53`. Returns `CWIST_ERROR_INVALID_PARAM` on invalid arguments or rejected predicates, `CWIST_ERROR_IO` on transport failure, and `CWIST_ERROR_PROTOCOL` if no row is returned or the value cannot be represented as `int64_t`. `*out` is left unchanged on failure.

## Column-Typed Result Sets

### `cwist_orm_query_typed`
```c
cwist_error_t cwist_orm_query_typed(cwist_orm_t *orm, const char *sql,
                                    cwist_orm_result_t **result);
```
Executes a `SELECT` query and populates `*result` with cells typed by their SQLite storage class (`CWIST_ORM_TYPE_TEXT` stays text even when containing digits, `CWIST_ORM_TYPE_INTEGER` keeps exact 64-bit values, and `CWIST_ORM_TYPE_NULL` is distinct from empty strings). Returns `CWIST_ERROR_INVALID_PARAM`, `CWIST_ERROR_IO`, or `CWIST_ERROR_PROTOCOL` on failure with `*result = NULL`.

### `cwist_orm_result_free`
```c
void cwist_orm_result_free(cwist_orm_result_t *result);
```
Frees a result set returned by `cwist_orm_query_typed()`. Safe to call with `NULL`.

### `cwist_orm_result_column_index`
```c
size_t cwist_orm_result_column_index(const cwist_orm_result_t *result,
                                     const char *column);
```
Returns the zero-based column index matching `column`, or `result->column_count` if not found (or if either argument is `NULL`).

### `cwist_orm_result_cell`
```c
const cwist_orm_value_t *cwist_orm_result_cell(const cwist_orm_result_t *result,
                                               size_t row, size_t column);
```
Returns a borrowed pointer to cell `(row, column)`, or `NULL` if out of range or `result` is `NULL`. Valid until `cwist_orm_result_free()`.

## Example

```c
#include <cwist/core/orm/orm.h>
#include <cwist/core/orm/orm_socket.h>
#include <stdio.h>

int main(void) {
    int fd = cwist_db_transfer_sqlite_to_socket(":memory:");
    if (fd < 0) return 1;

    cwist_orm_t *orm = cwist_orm_open_socket(fd);
    cwist_orm_immediate_commit(true);
    cwist_orm_exec(orm, "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT, age INTEGER)");

    cJSON *row = cJSON_Parse("{\"name\":\"Alice\",\"age\":30}");
    int64_t new_id = 0;
    cwist_orm_insert_returning_i64(orm, "users", row, "id", &new_id);
    cJSON_Delete(row);

    cwist_orm_result_t *res = NULL;
    if (cwist_orm_query_typed(orm, "SELECT id, name, age FROM users", &res).err_i16 == 0) {
        size_t name_col = cwist_orm_result_column_index(res, "name");
        const cwist_orm_value_t *cell = cwist_orm_result_cell(res, 0, name_col);
        if (cell && cell->type == CWIST_ORM_TYPE_TEXT) {
            printf("id=%lld name=%s\n", (long long)new_id, cell->text);
        }
        cwist_orm_result_free(res);
    }

    cwist_orm_close_socket(orm);
    return 0;
}
```
