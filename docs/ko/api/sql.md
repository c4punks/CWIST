# 데이터베이스 API

*헤더:* `<cwist/core/db/sql.h>`

SQLite3 데이터베이스 작업을 감싼 래퍼입니다.

### `cwist_db_open`
```c
cwist_error_t cwist_db_open(cwist_db **db, const char *path);
```
SQLite 데이터베이스 파일에 연결합니다.
이 연결은 `cwist_db_pool`과 마찬가지로 락을 최대 5000 ms까지 기다립니다(`sqlite3_busy_timeout`). `cwist_db_exec()`와 `cwist_db_query()`는 연결 설정을 바꾸지 않습니다.

### `cwist_db_open_memory`
```c
cwist_error_t cwist_db_open_memory(cwist_db **db, const void *buf, size_t len, int readonly);
```
메모리에 있는 SQLite 이미지(예: WASM이나 엣지 호스트가 가져온 blob)에서
`sqlite3_deserialize`로 데이터베이스를 엽니다. 이미지는 복사되므로 `buf`의 소유권은 호출자에게
남습니다. `readonly != 0`이면 쓰기를 `SQLITE_READONLY`로 거부합니다.

### `cwist_db_serialize`
```c
cwist_error_t cwist_db_serialize(cwist_db *db, void **out, size_t *out_len);
```
데이터베이스를 새로 할당한 이미지 버퍼에 직렬화합니다. 이 버퍼는 `cwist_free()`로 해제합니다.
blob으로 다시 저장하거나 `cwist_db_open_memory()`에 넘길 때 쓰기 좋습니다.

### `cwist_db_exec`
```c
cwist_error_t cwist_db_exec(cwist_db *db, const char *sql);
```
쿼리가 아닌 SQL 명령(INSERT, UPDATE, DELETE)을 실행합니다. NULL 핸들이나 SQL 포인터로
호출하면 `err_i16 = -1`을 반환하므로, 호출자가 입력을 안전하게 검사할 수 있습니다.

### `cwist_db_query`
```c
cwist_error_t cwist_db_query(cwist_db *db, const char *sql, cJSON **result);
```
SELECT 쿼리를 실행합니다. 성공하면 `result`에 객체로 이루어진 cJSON 배열을 채우고, 검증이나
SQLite 실행이 실패하면 `NULL`로 되돌립니다. NULL이 아닌 값은 SQLite 타입과 상관없이 모두
JSON 문자열(`"id":1`이 아니라 `"id":"1"`)이고, NULL은 JSON `null`입니다. 숫자는 직접 변환하거나
컬럼 타입을 유지하는 ORM을 쓰세요.

### `cwist_db_exec_params`
```c
cwist_error_t cwist_db_exec_params(cwist_db *db, const char *sql, int n_params,
                                   const char *const *param_values);
```
`?` 또는 `?N` 자리표시자를 사용하는 단일 파라미터화 비쿼리 SQL 문(INSERT, UPDATE, DELETE)을
실행합니다. `n_params`는 0 이상이어야 합니다. `param_values`의 `NULL` 항목은
`sqlite3_bind_null()`로, `NULL`이 아닌 항목은 `sqlite3_bind_text(..., SQLITE_TRANSIENT)`로
바인딩합니다. 성공하면 `err_i16 == 0`인 태그 `cwist_error_t`를 반환합니다.

### `cwist_db_query_params`
```c
cwist_error_t cwist_db_query_params(cwist_db *db, const char *sql, int n_params,
                                    const char *const *param_values, cJSON **result);
```
`?` 또는 `?N` 자리표시자를 사용하는 단일 파라미터화 SELECT 쿼리를 실행하고 객체로 이루어진 cJSON
배열을 `*result`에 채웁니다(호출자가 `cJSON_Delete()`로 해제). 컬럼 표현은 `cwist_db_query()`와
같아서 NULL이 아닌 값은 JSON 문자열, SQL `NULL`은 JSON `null`이 됩니다. `*result`는 호출 시
`NULL`로 초기화되며 실패 시 `NULL`로 남습니다. 성공하면 `err_i16 == 0`인 태그 `cwist_error_t`를
반환합니다.

핸들은 `cwist_app_use_db(app, "app.db");`로 프레임워크와 연동하세요. 그러면 들어오는 모든
`cwist_http_request`가 `req->db`에서 이 포인터를 노출합니다.

## 스키마 마이그레이션

*헤더:* `<cwist/core/db/migrate.h>`

### 반환 코드

| 상수 | 값 | 의미 |
|---|---|---|
| `CWIST_MIGRATE_OK` | `0` | 성공 |
| `CWIST_MIGRATE_ERR_GENERIC` | `-1` | 일반 실패 |
| `CWIST_MIGRATE_ERR_SQL` | `-2` | SQLite 에러 |
| `CWIST_MIGRATE_ERR_ARGS` | `-3` | NULL 또는 잘못된 인자 |

### `cwist_migration_t`
```c
typedef struct cwist_migration_t {
    int         version;   /* 단조 증가하는 정수 */
    const char *name;      /* 사람이 읽는 이름 */
    const char *up_sql;    /* 적용 SQL. 여러 문장은 ';'로 구분 */
    const char *down_sql;  /* 롤백 SQL. NULL이면 되돌릴 수 없음 */
} cwist_migration_t;
```

### `cwist_migrate_up`
```c
int cwist_migrate_up(sqlite3 *db, const cwist_migration_t *migrations, int count);
```
현재 스키마 버전보다 높은 버전의 마이그레이션을 버전 오름차순으로 모두 적용합니다. 마이그레이션마다 별도 트랜잭션 안에서 실행하며, 실패하면 트랜잭션을 롤백하고 에러 코드를 반환합니다. `migrations` 배열은 정렬되어 있지 않아도 됩니다.

### `cwist_migrate_down`
```c
int cwist_migrate_down(sqlite3 *db, const cwist_migration_t *migrations, int count, int steps);
```
가장 최근에 적용한 마이그레이션 `steps`개를 롤백합니다. `0`을 넘기면 전부 롤백합니다. `down_sql`이 `NULL`인 마이그레이션은 건너뜁니다. 롤백은 하나씩 트랜잭션 안에서 실행합니다.

### `cwist_migrate_version`
```c
int cwist_migrate_version(sqlite3 *db);
```
지금까지 적용된 가장 높은 버전 번호를 반환합니다. 적용된 마이그레이션이 없으면 `0`, 에러면 `-1`입니다. 시작 시점에 조건부 마이그레이션 로직을 실행할지 판단할 때 유용합니다.
