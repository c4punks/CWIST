# 데이터베이스 드라이버, 풀, 마이그레이션, 동기화 및 암호화 API

*헤더:* `<cwist/core/db/pool.h>`, `<cwist/core/db/pg.h>`, `<cwist/core/db/mysql.h>`, `<cwist/core/db/migrate.h>`, `<cwist/core/db/nuke_db.h>`, `<cwist/net/db_sync/db_sync.h>`, `<cwist/security/db_crypt/db_crypt.h>`

SQLite 커넥션 풀, PostgreSQL 및 MySQL/MariaDB 클라이언트 드라이버, 스키마 마이그레이션, WAL 기반 미러링을 제공하는 NukeDB, SQLite 블롭 암호화 및 서버 간 데이터베이스 동기화 API입니다.

## SQLite 커넥션 풀

*헤더:* `<cwist/core/db/pool.h>`

### `cwist_db_pool_t`
```c
typedef struct cwist_db_pool cwist_db_pool_t;
```
SQLite `cwist_db` 연결 풀을 나타내는 불투명 핸들입니다.

### `cwist_db_pool_create`
```c
cwist_db_pool_t *cwist_db_pool_create(const char *path, size_t max_conns);
```
`path`(또는 `":memory:"`)에 대해 최소 1개 이상(`max_conns >= 1`)의 연결을 관리하는 풀을 생성합니다. 실패 시 `NULL`을 반환합니다.

### `cwist_db_pool_destroy`
```c
void cwist_db_pool_destroy(cwist_db_pool_t *pool);
```
풀을 파괴하고 모든 연결을 닫습니다. 대여 중인 연결이 모두 반납될 때까지 대기합니다.

### `cwist_db_pool_destroy_timeout`
```c
bool cwist_db_pool_destroy_timeout(cwist_db_pool_t *pool, int timeout_ms);
```
종료를 시작하고 남은 대여 연결이 반납될 때까지 최대 `timeout_ms`밀리초(`-1`은 무기한 대기) 기다린 뒤 `pool`을 해제합니다. 파괴에 성공하면 `true`를 반환합니다. 타임아웃 시 `false`를 반환하며, `pool`은 새 대여만 차단된 채 할당 상태로 유지되어 `cwist_db_pool_release()`를 안전하게 호출할 수 있습니다.

### `cwist_db_pool_acquire` / `cwist_db_pool_acquire_timeout`
```c
cwist_db *cwist_db_pool_acquire(cwist_db_pool_t *pool);
cwist_db *cwist_db_pool_acquire_timeout(cwist_db_pool_t *pool, int timeout_ms);
```
풀에서 연결을 하나 대여합니다. `cwist_db_pool_acquire()`는 연결이 생길 때까지 대기하고, `cwist_db_pool_acquire_timeout()`은 최대 `timeout_ms`밀리초만 대기합니다. 오류, 종료 상태, 타임아웃 시 `NULL`을 반환합니다.

### `cwist_db_pool_release` / `cwist_db_pool_in_use`
```c
void cwist_db_pool_release(cwist_db_pool_t *pool, cwist_db *conn);
size_t cwist_db_pool_in_use(cwist_db_pool_t *pool);
```
대여한 연결을 풀에 반납하거나 현재 대여 중인 연결 수를 조회합니다.

### `cwist_db_pool_exec` / `cwist_db_pool_query`
```c
cwist_error_t cwist_db_pool_exec(cwist_db_pool_t *pool, const char *sql);
cwist_error_t cwist_db_pool_query(cwist_db_pool_t *pool, const char *sql, cJSON **result);
cwist_error_t cwist_db_pool_exec_params(cwist_db_pool_t *pool, const char *sql, int n_params,
                                        const char *const *param_values);
cwist_error_t cwist_db_pool_query_params(cwist_db_pool_t *pool, const char *sql, int n_params,
                                         const char *const *param_values, cJSON **result);
```
풀에서 연결을 대여해 명령이나 쿼리를 실행하고 자동으로 연결을 반납합니다. `_params` 변형은 `cwist_db_exec_params()`와 `cwist_db_query_params()`를 통해 `?` 또는 `?N` 자리표시자에 `n_params`개의 nullable 텍스트 파라미터를 바인딩합니다.

## PostgreSQL 클라이언트 드라이버

*헤더:* `<cwist/core/db/pg.h>`

### `cwist_pg_t` / `cwist_pg_pool_t`
```c
typedef struct cwist_pg cwist_pg_t;
typedef struct cwist_pg_pool cwist_pg_pool_t;
```
`libpq` 기반의 불투명 PostgreSQL 연결 및 스레드 안전 커넥션 풀 핸들입니다.

### `cwist_pg_connect` / `cwist_pg_disconnect` / `cwist_pg_is_connected`
```c
cwist_pg_t *cwist_pg_connect(const char *conninfo);
void cwist_pg_disconnect(cwist_pg_t *pg);
bool cwist_pg_is_connected(cwist_pg_t *pg);
```
`libpq` 연결 문자열(`"host=localhost dbname=test user=postgres"`) 또는 URI(`"postgresql://user:pass@host:port/dbname"`)로 연결합니다. 연결과 쿼리에는 각각 5초와 30초의 마감 시간이 적용되며 전송 실패 시 연결을 닫습니다. 할당이나 연결 실패 시 `NULL`을 반환합니다.

### `cwist_pg_exec` / `cwist_pg_exec_params`
```c
cwist_error_t cwist_pg_exec(cwist_pg_t *pg, const char *sql);
cwist_error_t cwist_pg_exec_params(cwist_pg_t *pg, const char *sql, int n_params,
                                   const char *const *param_values, cJSON **out_rows);
```
`cwist_pg_exec()`은 결과 행이 없는 DDL/DML을 실행합니다. `cwist_pg_exec_params()`는 `$1, $2, ...` 자리표시자를 사용하는 파라미터화 쿼리를 실행하고 컬럼 이름을 문자열 값에 매핑한 `cJSON` 객체 배열을 `*out_rows`에 반환합니다(호출자가 `cJSON_Delete()`로 해제).

### `cwist_pg_begin` / `cwist_pg_commit` / `cwist_pg_rollback` / `cwist_pg_last_error`
```c
cwist_error_t cwist_pg_begin(cwist_pg_t *pg);
cwist_error_t cwist_pg_commit(cwist_pg_t *pg);
cwist_error_t cwist_pg_rollback(cwist_pg_t *pg);
const char *cwist_pg_last_error(cwist_pg_t *pg);
```
명시적 트랜잭션을 제어하고 최근 PostgreSQL 백엔드 오류 메시지(오류가 없으면 빈 문자열)를 조회합니다.

### `cwist_pg_ping` / `cwist_pg_set_timeout_ms`
```c
bool cwist_pg_ping(cwist_pg_t *pg);
void cwist_pg_set_timeout_ms(cwist_pg_t *pg, int query_timeout_ms);
```
`cwist_pg_ping()`은 연결 상태를 확인하고 가벼운 왕복 쿼리를 실행해 능동 헬스 체크를 수행하며, 정상 응답 시 `true`를 반환합니다. `cwist_pg_set_timeout_ms()`는 쿼리당 타임아웃을 밀리초 단위로 설정하며, `0` 이하의 값을 넘기면 기본값 `30000` ms로 되돌립니다.

### PostgreSQL 커넥션 풀
```c
cwist_pg_pool_t *cwist_pg_pool_create(const char *conninfo, size_t size);
void cwist_pg_pool_destroy(cwist_pg_pool_t *pool);
cwist_pg_t *cwist_pg_pool_acquire(cwist_pg_pool_t *pool);
void cwist_pg_pool_release(cwist_pg_pool_t *pool, cwist_pg_t *conn);
cwist_error_t cwist_pg_pool_exec(cwist_pg_pool_t *pool, const char *sql);
cwist_error_t cwist_pg_pool_exec_params(cwist_pg_pool_t *pool, const char *sql, int n_params,
                                        const char *const *param_values, cJSON **out_rows);
```
`cwist_pg_pool_create()`는 `conninfo`로 `size`개(`>= 1`)의 `libpq` 연결을 관리하는 스레드 안전 풀을 생성합니다(잘못된 인자나 연결 실패 시 `NULL` 반환). `cwist_pg_pool_acquire()`는 연결을 사용할 수 있을 때까지 대기하며 오류나 종료 시 `NULL`을 반환합니다. `cwist_pg_pool_release()`는 열린 트랜잭션을 자동 롤백하고 비정상 핸들의 재연결을 시도한 뒤 `conn`을 `pool`에 반납합니다. `cwist_pg_pool_destroy()`는 대여 중인 모든 연결이 반납될 때까지 기다린 뒤 풀을 해제하며 `NULL`에서는 아무것도 하지 않습니다. `cwist_pg_pool_exec()`과 `cwist_pg_pool_exec_params()`는 풀 연결 대여, 실행, 반납을 한 번에 처리합니다.

## MySQL / MariaDB 클라이언트 드라이버

*헤더:* `<cwist/core/db/mysql.h>`

### `cwist_mysql_t` / `cwist_mysql_pool_t`
```c
typedef struct cwist_mysql cwist_mysql_t;
typedef struct cwist_mysql_pool cwist_mysql_pool_t;
```
불투명 MySQL/MariaDB 연결 및 스레드 안전 커넥션 풀 핸들입니다.

### `cwist_mysql_connect` / `cwist_mysql_disconnect` / `cwist_mysql_is_connected`
```c
cwist_mysql_t *cwist_mysql_connect(const char *conninfo);
void cwist_mysql_disconnect(cwist_mysql_t *mysql);
bool cwist_mysql_is_connected(cwist_mysql_t *mysql);
```
키-값 문자열(`"host=localhost dbname=test user=root password=secret port=3306"`) 또는 URI(`"mysql://user:pass@host:port/dbname"`)로 연결합니다. 키-값 형식에서는 초 단위의 `connect_timeout`, `read_timeout`, `write_timeout`(기본값: 5, 30, 30)을 지정할 수 있습니다. 실패 시 `NULL`을 반환합니다.

### `cwist_mysql_exec` / `cwist_mysql_exec_params`
```c
cwist_error_t cwist_mysql_exec(cwist_mysql_t *mysql, const char *sql);
cwist_error_t cwist_mysql_exec_params(cwist_mysql_t *mysql, const char *sql, int n_params,
                                      const char *const *param_values, cJSON **out_rows);
```
`cwist_mysql_exec()`은 결과 행이 없는 원시 DDL/DML을 실행합니다. `cwist_mysql_exec_params()`는 `?` 자리표시자를 사용한 파라미터화 쿼리를 실행하고 행 객체로 구성된 `cJSON` 배열을 `*out_rows`에 채웁니다(호출자가 `cJSON_Delete()`로 해제).

### `cwist_mysql_begin` / `cwist_mysql_commit` / `cwist_mysql_rollback` / `cwist_mysql_last_error`
```c
cwist_error_t cwist_mysql_begin(cwist_mysql_t *mysql);
cwist_error_t cwist_mysql_commit(cwist_mysql_t *mysql);
cwist_error_t cwist_mysql_rollback(cwist_mysql_t *mysql);
const char *cwist_mysql_last_error(cwist_mysql_t *mysql);
```
트랜잭션 제어 및 백엔드 오류 문자열 조회 함수입니다.

### `cwist_mysql_ping`
```c
bool cwist_mysql_ping(cwist_mysql_t *mysql);
```
`mysql_ping()`으로 능동 헬스 체크를 수행합니다. 연결이 정상 응답하면 `true`, 그렇지 않으면 `false`를 반환합니다.

### MySQL / MariaDB 커넥션 풀
```c
cwist_mysql_pool_t *cwist_mysql_pool_create(const char *conninfo, size_t size);
void cwist_mysql_pool_destroy(cwist_mysql_pool_t *pool);
cwist_mysql_t *cwist_mysql_pool_acquire(cwist_mysql_pool_t *pool);
void cwist_mysql_pool_release(cwist_mysql_pool_t *pool, cwist_mysql_t *conn);
cwist_error_t cwist_mysql_pool_exec(cwist_mysql_pool_t *pool, const char *sql);
cwist_error_t cwist_mysql_pool_exec_params(cwist_mysql_pool_t *pool, const char *sql, int n_params,
                                           const char *const *param_values, cJSON **out_rows);
```
`cwist_mysql_pool_create()`는 `size`개(`>= 1`)의 연결을 관리하는 스레드 안전 풀을 생성합니다(`conninfo`는 `ssl_mode`, `charset`, `socket`, 타임아웃 옵션을 지원하며 잘못된 인자나 연결 실패 시 `NULL` 반환). `cwist_mysql_pool_acquire()`는 연결이 생길 때까지 대기하며 오류나 종료 시 `NULL`을 반환합니다. `cwist_mysql_pool_release()`는 열린 트랜잭션을 롤백하고 비정상 핸들의 재연결을 시도한 뒤 `conn`을 `pool`에 반납합니다. `cwist_mysql_pool_destroy()`는 대여 중인 모든 연결이 반납될 때까지 기다린 뒤 풀을 해제하며 `NULL`에서는 아무것도 하지 않습니다. `cwist_mysql_pool_exec()`과 `cwist_mysql_pool_exec_params()`는 풀 연결을 이용해 명령과 파라미터화 쿼리를 자동으로 실행합니다.

## 스키마 마이그레이션

*헤더:* `<cwist/core/db/migrate.h>`

적용된 마이그레이션은 `_cwist_migrations` 테이블에 기록되며 각 단계가 개별 트랜잭션 안에서 실행됩니다.

### 반환 코드

| 상수 | 값 | 의미 |
|---|---|---|
| `CWIST_MIGRATE_OK` | `0` | 성공 |
| `CWIST_MIGRATE_ERR_GENERIC` | `-1` | 일반 실패 |
| `CWIST_MIGRATE_ERR_SQL` | `-2` | SQLite 오류 |
| `CWIST_MIGRATE_ERR_ARGS` | `-3` | `NULL` 또는 잘못된 인자 |

### `cwist_migration_t`
```c
typedef struct cwist_migration_t {
    int version;
    const char *name;
    const char *up_sql;
    const char *down_sql;
} cwist_migration_t;
```
단일 마이그레이션 단계를 정의합니다. `version`은 단조 증가하는 양의 정수이며, `up_sql`은 `;`로 구분된 다중 문장을 포함할 수 있습니다. `down_sql == NULL`은 되돌릴 수 없는 마이그레이션을 뜻합니다.

### `cwist_migrate_up` / `cwist_migrate_down` / `cwist_migrate_version`
```c
int cwist_migrate_up(sqlite3 *db, const cwist_migration_t *migrations, int count);
int cwist_migrate_down(sqlite3 *db, const cwist_migration_t *migrations, int count, int steps);
int cwist_migrate_version(sqlite3 *db);
```
`cwist_migrate_up()`은 `migrations`를 정렬해 `_cwist_migrations`에 없는 모든 버전을 오름차순으로 개별 트랜잭션에서 적용합니다(실패 시 롤백). `cwist_migrate_down()`은 최근 적용된 `steps`개 마이그레이션을 롤백하며(`0`은 전체 롤백), 적용된 비가역 마이그레이션(`down_sql == NULL`)은 롤백 경계로 동작해 오류를 반환하고 중단합니다. `cwist_migrate_version()`은 적용된 최고 버전 번호를 반환하며 미적용 시 `0`, 오류 시 `-1`을 반환합니다.

## NukeDB 영속 미러

*헤더:* `<cwist/core/db/nuke_db.h>`

WAL 내구성을 갖춘 단일 디스크 기반 SQLite 핸들을 안정적으로 유지하면서, 빠른 직렬화와 스냅샷을 위한 선택적 인메모리 미러를 디스크로부터 갱신합니다.

### 반환 코드

| 상수 | 값 | 의미 |
|---|---|---|
| `CWIST_NUKE_OK` | `0` | 성공 |
| `CWIST_NUKE_ERR_GENERIC` | `-1` | 일반 실패 |
| `CWIST_NUKE_ERR_LOW_MEMORY` | `-2` | 저메모리 폴백 |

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
디스크 핸들, 선택적 인메모리 미러, 동기화 설정 및 폴백 모드를 보관하는 내부 상태 구조체입니다.

### 생명주기 및 동기화 함수
```c
int cwist_nuke_init(const char *disk_path, int sync_interval_ms);
int cwist_nuke_sync(void);
int cwist_nuke_force_disk_mode(void);
void cwist_nuke_close(void);
sqlite3 *cwist_nuke_get_db(void);
void cwist_nuke_signal_handler(int signum);
```
`cwist_nuke_init()`은 `disk_path`를 열어 미러를 적재하고 `SIGINT`/`SIGTERM` 시그널 핸들러를 등록하며 `sync_interval_ms > 0`이면 주기적 동기화 스레드를 시작합니다. `cwist_nuke_get_db()`는 안정적인 디스크 기반 `sqlite3 *` 핸들을 반환합니다(초기화 전이나 종료 후에는 `NULL`). `cwist_nuke_sync()`는 디스크로부터 미러를 갱신하고, `cwist_nuke_force_disk_mode()`는 활성 핸들을 바꾸지 않고 미러만 해제하며, `cwist_nuke_close()`는 최종 동기화 후 핸들을 닫습니다.

### `cwist_nuke_serialize` / `cwist_nuke_deserialize`
```c
unsigned char *cwist_nuke_serialize(sqlite3_int64 *out_size);
int cwist_nuke_deserialize(unsigned char *data, sqlite3_int64 data_len);
```
`cwist_nuke_serialize()`는 `sqlite3_malloc()`으로 할당한 원시 SQLite 바이트 이미지를 반환하며(`sqlite3_free()`로 해제), 실패 시 `NULL`을 반환합니다. `cwist_nuke_deserialize()`는 `sqlite3_malloc()`으로 할당된 이미지로 디스크 데이터베이스와 인메모리 미러를 모두 교체합니다. 성공과 실패 모두에서 `data` 소유권이 SQLite로 이전되므로 호출 후 직접 해제하지 마세요.

## 데이터베이스 블롭 암호화

*헤더:* `<cwist/security/db_crypt/db_crypt.h>`

호출자가 관리하는 32바이트 키 암호화 키(KEK)와 봉인마다 무작위 생성되는 32바이트 데이터 암호화 키(DEK)를 사용하는 2계층 AES-256-CBC + HMAC-SHA256 암호화입니다. 버전 3은 HKDF-SHA256으로 래핑 키와 MAC 키를 독립적으로 파생합니다.

### 상수

| 상수 | 값 | 의미 |
|---|---|---|
| `CWIST_DB_CRYPT_OK` | `0` | 성공 |
| `CWIST_DB_CRYPT_ERR_ARGS` | `-1` | 잘못된 인자 |
| `CWIST_DB_CRYPT_ERR_CRYPTO` | `-2` | 암호화 또는 MAC 검증 실패 |
| `CWIST_DB_CRYPT_ERR_FORMAT` | `-3` | 잘못된 헤더 또는 미지원 버전 |
| `CWIST_DB_CRYPT_ERR_MEM` | `-4` | 메모리 할당 실패 |
| `CWIST_DB_CRYPT_KEY_LEN` | `32` | AES-256 키 길이(바이트) |
| `CWIST_DB_CRYPT_IV_LEN` | `16` | AES 블록 / IV 길이(바이트) |
| `CWIST_DB_CRYPT_HDR_LEN` | `109` | 암호문 앞의 와이어 헤더 크기 |

### `cwist_db_crypt_ctx_t`
```c
typedef struct cwist_db_crypt_ctx_t {
    unsigned char kek[CWIST_DB_CRYPT_KEY_LEN];
} cwist_db_crypt_ctx_t;
```
호출자가 관리하는 32바이트 키 암호화 키(KEK)입니다.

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
`cwist_db_crypt_seal()`은 `sqlite_bytes`를 인증된 v3 블롭으로 암호화합니다. `cwist_db_crypt_open()`은 HMAC을 검증하고 v3 블롭만 허용합니다. `cwist_db_crypt_open_legacy()`는 마이그레이션 용도로 비인증 레거시 v1 블롭을 명시적으로 복호화합니다(사용 전 검증 후 다시 봉인해야 합니다). 세 함수 모두 호출자가 해제해야 하는 힙 버퍼를 반환하며 실패 시 `NULL`을 반환합니다.

## 서버 간 데이터베이스 동기화

*헤더:* `<cwist/net/db_sync/db_sync.h>`

`cwist_db_crypt_ctx_t`의 KEK에 바인딩된 상호 인증 논스 핸드셰이크를 사용해 TCP로 봉인된 SQLite 스냅샷을 전송합니다.

### 상수

| 상수 | 값 | 의미 |
|---|---|---|
| `CWIST_DB_SYNC_DEFAULT_PORT` | `9877` | 기본 동기화 TCP 포트 |
| `CWIST_DB_SYNC_OK` | `0` | 성공 |
| `CWIST_DB_SYNC_ERR_ARGS` | `-1` | 잘못된 인자 |
| `CWIST_DB_SYNC_ERR_NET` | `-2` | 소켓 또는 I/O 오류 |
| `CWIST_DB_SYNC_ERR_CRYPTO` | `-3` | 인증 또는 복호화 실패 |
| `CWIST_DB_SYNC_ERR_MEM` | `-4` | 메모리 할당 실패 |
| `CWIST_DB_SYNC_ERR_PROTO` | `-5` | 프로토콜 프레이밍 불일치 |

### `cwist_db_sync_serve` / `cwist_db_sync_pull`
```c
int cwist_db_sync_serve(sqlite3 *db, const cwist_db_crypt_ctx_t *ctx, int port);
int cwist_db_sync_pull(const char *host, int port, const cwist_db_crypt_ctx_t *ctx,
                       unsigned char **out_bytes, size_t *out_len);
```
`cwist_db_sync_serve()`는 `db`를 직렬화하고 `ctx`로 봉인한 뒤 `port`에서 대기하다가 인증된 클라이언트 1개를 수락해 블롭을 전송하고 반환합니다(미인증 피어는 단발 전송을 소비하지 않고 거부됩니다). `cwist_db_sync_pull()`은 `host:port`에 연결해 서버와 블롭 인증자를 모두 검증한 뒤 복호화한 원시 SQLite 바이트를 `*out_bytes`에 반환합니다(호출자가 해제).

## 예제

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
