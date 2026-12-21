# Database Drivers, Pool, Migrations, Sync, and Encryption API

*Headers:* `<cwist/core/db/pool.h>`, `<cwist/core/db/pg.h>`, `<cwist/core/db/mysql.h>`, `<cwist/core/db/migrate.h>`, `<cwist/core/db/nuke_db.h>`, `<cwist/net/db_sync/db_sync.h>`, `<cwist/security/db_crypt/db_crypt.h>`

Database connection pooling, PostgreSQL and MySQL/MariaDB client drivers, schema migrations, NukeDB WAL-backed mirroring, encrypted SQLite blob sealing, and server-to-server database synchronization.

## SQLite Connection Pool

*Header:* `<cwist/core/db/pool.h>`

### `cwist_db_pool_t`
```c
typedef struct cwist_db_pool cwist_db_pool_t;
```
Opaque handle for a pool of SQLite `cwist_db` connections.

### `cwist_db_pool_create`
```c
cwist_db_pool_t *cwist_db_pool_create(const char *path, size_t max_conns);
```
Creates a connection pool for `path` (or `":memory:"`) with at least one connection (`max_conns >= 1`). Returns `NULL` on failure.

### `cwist_db_pool_destroy`
```c
void cwist_db_pool_destroy(cwist_db_pool_t *pool);
```
Destroys the pool and closes all connections. Waits for checked-out connections to be released.

### `cwist_db_pool_destroy_timeout`
```c
bool cwist_db_pool_destroy_timeout(cwist_db_pool_t *pool, int timeout_ms);
```
Begins shutdown and waits up to `timeout_ms` milliseconds (`-1` waits indefinitely) for outstanding leases to return before freeing `pool`. Returns `true` if destroyed; on timeout returns `false` while keeping `pool` allocated, closed to new acquisitions, and safe for `cwist_db_pool_release()`.

### `cwist_db_pool_acquire` / `cwist_db_pool_acquire_timeout`
```c
cwist_db *cwist_db_pool_acquire(cwist_db_pool_t *pool);
cwist_db *cwist_db_pool_acquire_timeout(cwist_db_pool_t *pool, int timeout_ms);
```
Checks out a connection from `pool`. `cwist_db_pool_acquire()` blocks until one is available; `cwist_db_pool_acquire_timeout()` waits at most `timeout_ms` milliseconds. Returns `NULL` on error, shutdown, or timeout.

### `cwist_db_pool_release` / `cwist_db_pool_in_use`
```c
void cwist_db_pool_release(cwist_db_pool_t *pool, cwist_db *conn);
size_t cwist_db_pool_in_use(cwist_db_pool_t *pool);
```
Returns a checked-out connection to `pool`, or queries the count of currently checked-out connections.

### `cwist_db_pool_exec` / `cwist_db_pool_query`
```c
cwist_error_t cwist_db_pool_exec(cwist_db_pool_t *pool, const char *sql);
cwist_error_t cwist_db_pool_query(cwist_db_pool_t *pool, const char *sql, cJSON **result);
cwist_error_t cwist_db_pool_exec_params(cwist_db_pool_t *pool, const char *sql, int n_params,
                                        const char *const *param_values);
cwist_error_t cwist_db_pool_query_params(cwist_db_pool_t *pool, const char *sql, int n_params,
                                         const char *const *param_values, cJSON **result);
```
Acquires a pooled connection, executes the statement or query, and automatically releases the connection back to `pool`. The `_params` variants bind `n_params` nullable text parameters (`?` / `?N` placeholders) via `cwist_db_exec_params()` and `cwist_db_query_params()`.

## PostgreSQL Client Driver

*Header:* `<cwist/core/db/pg.h>`

### `cwist_pg_t` / `cwist_pg_pool_t`
```c
typedef struct cwist_pg cwist_pg_t;
typedef struct cwist_pg_pool cwist_pg_pool_t;
```
Opaque PostgreSQL connection and thread-safe connection pool handles backed by `libpq`.

### `cwist_pg_connect` / `cwist_pg_disconnect` / `cwist_pg_is_connected`
```c
cwist_pg_t *cwist_pg_connect(const char *conninfo);
void cwist_pg_disconnect(cwist_pg_t *pg);
bool cwist_pg_is_connected(cwist_pg_t *pg);
```
Connects using a `libpq` connection string (`"host=localhost dbname=test user=postgres"`) or URI (`"postgresql://user:pass@host:port/dbname"`). Connect and query operations enforce 5-second and 30-second deadlines respectively; a transport failure closes the connection. Returns `NULL` on allocation or connection failure.

### `cwist_pg_exec` / `cwist_pg_exec_params`
```c
cwist_error_t cwist_pg_exec(cwist_pg_t *pg, const char *sql);
cwist_error_t cwist_pg_exec_params(cwist_pg_t *pg, const char *sql, int n_params,
                                   const char *const *param_values, cJSON **out_rows);
```
`cwist_pg_exec()` runs DDL/DML without result rows. `cwist_pg_exec_params()` executes a parameterized query using `$1, $2, ...` placeholders and returns rows in `*out_rows` as a `cJSON` array of objects mapping column names to string values (caller frees with `cJSON_Delete()`).

### `cwist_pg_begin` / `cwist_pg_commit` / `cwist_pg_rollback` / `cwist_pg_last_error`
```c
cwist_error_t cwist_pg_begin(cwist_pg_t *pg);
cwist_error_t cwist_pg_commit(cwist_pg_t *pg);
cwist_error_t cwist_pg_rollback(cwist_pg_t *pg);
const char *cwist_pg_last_error(cwist_pg_t *pg);
```
Controls explicit transactions and retrieves the most recent PostgreSQL backend error message (or empty string if none).

### `cwist_pg_ping` / `cwist_pg_set_timeout_ms`
```c
bool cwist_pg_ping(cwist_pg_t *pg);
void cwist_pg_set_timeout_ms(cwist_pg_t *pg, int query_timeout_ms);
```
`cwist_pg_ping()` performs an active health check by verifying connection status and running a lightweight round-trip query (returns `true` if responsive). `cwist_pg_set_timeout_ms()` configures the per-query timeout in milliseconds; values `<= 0` restore the default `30000` ms timeout.

### PostgreSQL Connection Pool
```c
cwist_pg_pool_t *cwist_pg_pool_create(const char *conninfo, size_t size);
void cwist_pg_pool_destroy(cwist_pg_pool_t *pool);
cwist_pg_t *cwist_pg_pool_acquire(cwist_pg_pool_t *pool);
void cwist_pg_pool_release(cwist_pg_pool_t *pool, cwist_pg_t *conn);
cwist_error_t cwist_pg_pool_exec(cwist_pg_pool_t *pool, const char *sql);
cwist_error_t cwist_pg_pool_exec_params(cwist_pg_pool_t *pool, const char *sql, int n_params,
                                        const char *const *param_values, cJSON **out_rows);
```
`cwist_pg_pool_create()` opens `size` (`>= 1`) pooled `libpq` connections using `conninfo` (returns `NULL` on invalid arguments or connection failure). `cwist_pg_pool_acquire()` blocks until a connection is available (returns `NULL` on error or shutdown). `cwist_pg_pool_release()` automatically rolls back open transactions and attempts to reconnect unhealthy handles before returning `conn` to `pool`. `cwist_pg_pool_destroy()` waits for all leased connections to return and is a no-op on `NULL`. `cwist_pg_pool_exec()` and `cwist_pg_pool_exec_params()` acquire, execute, and release a pooled connection in one call.

## MySQL / MariaDB Client Driver

*Header:* `<cwist/core/db/mysql.h>`

### `cwist_mysql_t` / `cwist_mysql_pool_t`
```c
typedef struct cwist_mysql cwist_mysql_t;
typedef struct cwist_mysql_pool cwist_mysql_pool_t;
```
Opaque MySQL/MariaDB connection and thread-safe connection pool handles.

### `cwist_mysql_connect` / `cwist_mysql_disconnect` / `cwist_mysql_is_connected`
```c
cwist_mysql_t *cwist_mysql_connect(const char *conninfo);
void cwist_mysql_disconnect(cwist_mysql_t *mysql);
bool cwist_mysql_is_connected(cwist_mysql_t *mysql);
```
Connects using a key-value string (`"host=localhost dbname=test user=root password=secret port=3306"`) or URI (`"mysql://user:pass@host:port/dbname"`). Key-value strings accept `connect_timeout`, `read_timeout`, and `write_timeout` in seconds (defaults: 5, 30, 30). Returns `NULL` on failure.

### `cwist_mysql_exec` / `cwist_mysql_exec_params`
```c
cwist_error_t cwist_mysql_exec(cwist_mysql_t *mysql, const char *sql);
cwist_error_t cwist_mysql_exec_params(cwist_mysql_t *mysql, const char *sql, int n_params,
                                      const char *const *param_values, cJSON **out_rows);
```
`cwist_mysql_exec()` executes raw DDL/DML without result rows. `cwist_mysql_exec_params()` runs a parameterized query with `?` placeholders and populates `*out_rows` with a `cJSON` array of row objects (caller frees with `cJSON_Delete()`).

### `cwist_mysql_begin` / `cwist_mysql_commit` / `cwist_mysql_rollback` / `cwist_mysql_last_error`
```c
cwist_error_t cwist_mysql_begin(cwist_mysql_t *mysql);
cwist_error_t cwist_mysql_commit(cwist_mysql_t *mysql);
cwist_error_t cwist_mysql_rollback(cwist_mysql_t *mysql);
const char *cwist_mysql_last_error(cwist_mysql_t *mysql);
```
Transaction control and backend error string retrieval.

### `cwist_mysql_ping`
```c
bool cwist_mysql_ping(cwist_mysql_t *mysql);
```
Performs an active health check via `mysql_ping()`. Returns `true` if the connection responds cleanly, `false` otherwise.

### MySQL / MariaDB Connection Pool
```c
cwist_mysql_pool_t *cwist_mysql_pool_create(const char *conninfo, size_t size);
void cwist_mysql_pool_destroy(cwist_mysql_pool_t *pool);
cwist_mysql_t *cwist_mysql_pool_acquire(cwist_mysql_pool_t *pool);
void cwist_mysql_pool_release(cwist_mysql_pool_t *pool, cwist_mysql_t *conn);
cwist_error_t cwist_mysql_pool_exec(cwist_mysql_pool_t *pool, const char *sql);
cwist_error_t cwist_mysql_pool_exec_params(cwist_mysql_pool_t *pool, const char *sql, int n_params,
                                           const char *const *param_values, cJSON **out_rows);
```
`cwist_mysql_pool_create()` creates a thread-safe pool of `size` (`>= 1`) connections (`conninfo` supports `ssl_mode`, `charset`, `socket`, and timeout options; returns `NULL` on invalid arguments or connection failure). `cwist_mysql_pool_acquire()` blocks until a connection is available (returns `NULL` on error or shutdown). `cwist_mysql_pool_release()` rolls back open transactions and attempts to reconnect unhealthy handles before returning `conn` to `pool`. `cwist_mysql_pool_destroy()` waits for all leased connections to return and is a no-op on `NULL`. `cwist_mysql_pool_exec()` and `cwist_mysql_pool_exec_params()` run statements and parameterized queries on a pooled connection automatically.

## Schema Migrations

*Header:* `<cwist/core/db/migrate.h>`

Applied migrations are recorded in `_cwist_migrations` and executed inside individual transactions.

### Return Codes

| Constant | Value | Meaning |
|---|---|---|
| `CWIST_MIGRATE_OK` | `0` | Success |
| `CWIST_MIGRATE_ERR_GENERIC` | `-1` | General failure |
| `CWIST_MIGRATE_ERR_SQL` | `-2` | SQLite error |
| `CWIST_MIGRATE_ERR_ARGS` | `-3` | `NULL` or invalid arguments |

### `cwist_migration_t`
```c
typedef struct cwist_migration_t {
    int version;
    const char *name;
    const char *up_sql;
    const char *down_sql;
} cwist_migration_t;
```
Defines a single migration step. `version` is a positive monotonically increasing integer; `up_sql` may contain multiple `;`-separated statements; `down_sql == NULL` marks an irreversible migration.

### `cwist_migrate_up` / `cwist_migrate_down` / `cwist_migrate_version`
```c
int cwist_migrate_up(sqlite3 *db, const cwist_migration_t *migrations, int count);
int cwist_migrate_down(sqlite3 *db, const cwist_migration_t *migrations, int count, int steps);
int cwist_migrate_version(sqlite3 *db);
```
`cwist_migrate_up()` sorts `migrations` and applies every version missing from `_cwist_migrations` in ascending order inside separate transactions (rolling back on failure). `cwist_migrate_down()` rolls back the most recent `steps` applied migrations (`0` rolls back all); an applied irreversible migration (`down_sql == NULL`) is a hard rollback boundary and causes an error return. `cwist_migrate_version()` returns the highest applied version, `0` if none, or `-1` on error.

## NukeDB Persistent Mirror

*Header:* `<cwist/core/db/nuke_db.h>`

Maintains one stable disk-backed SQLite handle with WAL durability alongside an optional in-memory mirror refreshed from disk for fast serialization and snapshots.

### Return Codes

| Constant | Value | Meaning |
|---|---|---|
| `CWIST_NUKE_OK` | `0` | Success |
| `CWIST_NUKE_ERR_GENERIC` | `-1` | General failure |
| `CWIST_NUKE_ERR_LOW_MEMORY` | `-2` | Low-memory fallback |

### `cwist_nuke_db_t`
```c
typedef struct cwist_nuke_db_t {
    sqlite3 *mem_db;
    sqlite3 *disk_db;
    char *disk_path;
    bool auto_sync;
    int sync_interval_ms;
    bool is_disk_mode;
    bool load_successful;
} cwist_nuke_db_t;
```
Internal state tracking the disk-backed handle, optional in-memory mirror, sync configuration, and fallback mode.

### Lifecycle and Sync Functions
```c
int cwist_nuke_init(const char *disk_path, int sync_interval_ms);
int cwist_nuke_sync(void);
int cwist_nuke_force_disk_mode(void);
void cwist_nuke_close(void);
sqlite3 *cwist_nuke_get_db(void);
void cwist_nuke_signal_handler(int signum);
```
`cwist_nuke_init()` opens `disk_path`, loads the mirror, registers `SIGINT`/`SIGTERM` handlers, and starts a periodic sync thread when `sync_interval_ms > 0`. `cwist_nuke_get_db()` returns the stable disk-backed `sqlite3 *` handle (`NULL` before init or after close). `cwist_nuke_sync()` refreshes the mirror from disk; `cwist_nuke_force_disk_mode()` releases the mirror without replacing the active handle; `cwist_nuke_close()` performs a final sync and closes handles.

### `cwist_nuke_serialize` / `cwist_nuke_deserialize`
```c
unsigned char *cwist_nuke_serialize(sqlite3_int64 *out_size);
int cwist_nuke_deserialize(unsigned char *data, sqlite3_int64 data_len);
```
`cwist_nuke_serialize()` returns a raw SQLite byte image allocated via `sqlite3_malloc()` (free with `sqlite3_free()`), or `NULL` on failure. `cwist_nuke_deserialize()` replaces both the disk database and in-memory mirror with a `sqlite3_malloc()`-allocated image; ownership of `data` transfers to SQLite on both success and failure (do not free `data` afterward).

## Database Blob Encryption

*Header:* `<cwist/security/db_crypt/db_crypt.h>`

Two-level AES-256-CBC + HMAC-SHA256 encryption for SQLite byte images using a caller-managed 32-byte Key Encryption Key (KEK) and a per-seal random 32-byte Data Encryption Key (DEK). Version 3 derives independent wrapping and MAC keys via HKDF-SHA256.

### Constants

| Constant | Value | Meaning |
|---|---|---|
| `CWIST_DB_CRYPT_OK` | `0` | Success |
| `CWIST_DB_CRYPT_ERR_ARGS` | `-1` | Invalid arguments |
| `CWIST_DB_CRYPT_ERR_CRYPTO` | `-2` | Cryptographic or MAC failure |
| `CWIST_DB_CRYPT_ERR_FORMAT` | `-3` | Malformed header or unsupported version |
| `CWIST_DB_CRYPT_ERR_MEM` | `-4` | Allocation failure |
| `CWIST_DB_CRYPT_KEY_LEN` | `32` | AES-256 key length in bytes |
| `CWIST_DB_CRYPT_IV_LEN` | `16` | AES block / IV length in bytes |
| `CWIST_DB_CRYPT_HDR_LEN` | `109` | Wire header size before ciphertext |

### `cwist_db_crypt_ctx_t`
```c
typedef struct cwist_db_crypt_ctx_t {
    unsigned char kek[CWIST_DB_CRYPT_KEY_LEN];
} cwist_db_crypt_ctx_t;
```
Caller-managed 32-byte Key Encryption Key.

### `cwist_db_crypt_seal` / `cwist_db_crypt_open` / `cwist_db_crypt_open_legacy`
```c
unsigned char *cwist_db_crypt_seal(const cwist_db_crypt_ctx_t *ctx,
                                   const unsigned char *sqlite_bytes, size_t sqlite_len,
                                   size_t *out_len);
unsigned char *cwist_db_crypt_open(const cwist_db_crypt_ctx_t *ctx, const unsigned char *blob,
                                   size_t blob_len, size_t *out_len);
unsigned char *cwist_db_crypt_open_legacy(const cwist_db_crypt_ctx_t *ctx,
                                          const unsigned char *blob, size_t blob_len,
                                          size_t *out_len);
```
`cwist_db_crypt_seal()` encrypts `sqlite_bytes` into an authenticated v3 blob. `cwist_db_crypt_open()` verifies the HMAC and accepts v3 blobs only. `cwist_db_crypt_open_legacy()` explicitly decrypts unauthenticated legacy v1 blobs for migration (validate and reseal before use). All three return a heap buffer freed by the caller, or `NULL` on error.

## Server-to-Server Database Sync

*Header:* `<cwist/net/db_sync/db_sync.h>`

Transfers a sealed SQLite database snapshot over TCP using a mutually authenticated nonce handshake bound to the `cwist_db_crypt_ctx_t` KEK.

### Constants

| Constant | Value | Meaning |
|---|---|---|
| `CWIST_DB_SYNC_DEFAULT_PORT` | `9877` | Default sync TCP port |
| `CWIST_DB_SYNC_OK` | `0` | Success |
| `CWIST_DB_SYNC_ERR_ARGS` | `-1` | Invalid arguments |
| `CWIST_DB_SYNC_ERR_NET` | `-2` | Socket or I/O error |
| `CWIST_DB_SYNC_ERR_CRYPTO` | `-3` | Authentication or decryption failure |
| `CWIST_DB_SYNC_ERR_MEM` | `-4` | Allocation failure |
| `CWIST_DB_SYNC_ERR_PROTO` | `-5` | Protocol framing mismatch |

### `cwist_db_sync_serve` / `cwist_db_sync_pull`
```c
int cwist_db_sync_serve(sqlite3 *db, const cwist_db_crypt_ctx_t *ctx, int port);
int cwist_db_sync_pull(const char *host, int port, const cwist_db_crypt_ctx_t *ctx,
                       unsigned char **out_bytes, size_t *out_len);
```
`cwist_db_sync_serve()` serializes `db`, seals it with `ctx`, listens on `port`, accepts one authenticated client (unauthenticated peers are rejected without consuming the send), streams the blob, and returns. `cwist_db_sync_pull()` connects to `host:port`, verifies both server and blob authenticators, decrypts the snapshot, and stores the raw SQLite bytes in `*out_bytes` (caller frees).

## Example

```c
#include <cwist/core/db/pool.h>
#include <cwist/core/db/pg.h>
#include <stdio.h>

int main(void) {
    cwist_db_pool_t *pool = cwist_db_pool_create(":memory:", 4);
    if (!pool) return 1;

    cwist_db_pool_exec(pool, "CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT)");
    cwist_db_pool_exec(pool, "INSERT INTO items (name) VALUES ('widget')");

    cJSON *rows = NULL;
    if (cwist_db_pool_query(pool, "SELECT id, name FROM items", &rows).err_i16 == 0) {
        char *txt = cJSON_PrintUnformatted(rows);
        if (txt) {
            printf("%s\n", txt);
            free(txt);
        }
        cJSON_Delete(rows);
    }

    cwist_db_pool_destroy_timeout(pool, 2000);
    return 0;
}
```
