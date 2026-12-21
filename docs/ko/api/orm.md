# ORM API

*헤더:* `<cwist/core/orm/orm.h>`, `<cwist/core/orm/orm_socket.h>`

호출자가 `<sqlite3.h>`를 직접 포함하지 않고도 Unix 도메인 소켓을 통해 SQL 백엔드와 통신할 수 있는 소켓 기반 ORM 계층입니다.

`cJSON` 데이터 객체의 값은 이스케이프되며 테이블과 컬럼 식별자는 따옴표로 감쌉니다. 고수준 헬퍼의 `WHERE` 절은 `AND`로 연결된 비교식만 허용하며, `OR`, SQL 주석, 서브쿼리, 다중 문장은 거부됩니다. `SELECT` 컬럼 목록은 식별자와 쉼표만 허용합니다. `cwist_orm_exec()`와 `cwist_orm_query()`에 전달하는 원시 SQL 문자열은 그대로 전송되므로 신뢰할 수 없는 입력으로 조합해서는 안 됩니다.

## 타입 및 열거형

### `cwist_orm_t`
```c
typedef struct cwist_orm cwist_orm_t;
```
하부 SQL 소켓을 소유하는 불투명(opaque) ORM 세션 핸들입니다.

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
고수준 헬퍼에서 식별자 인용, 불리언 리터럴, `RETURNING` 구문 생성에 사용하는 SQL 방언입니다. 기본값은 `CWIST_ORM_SQLITE`입니다.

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
`cwist_orm_query_typed()`가 반환하는 셀의 스토리지 클래스이며 SQLite 컬럼 스토리지 클래스(`sqlite3_column_type()`)에 대응합니다.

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
타입이 보존된 결과 집합의 단일 셀입니다. `type`에 따라 하나의 페이로드 필드만 유효합니다. `CWIST_ORM_TYPE_INTEGER`는 `i64`(`2^53` 초과 정수 정확도 유지), `CWIST_ORM_TYPE_REAL`은 `real`, `CWIST_ORM_TYPE_TEXT`는 `text`(`NULL` 아님), `CWIST_ORM_TYPE_BLOB`은 `(blob, blob_len)`(빈 BLOB이면 `blob`은 `NULL`)을 사용합니다. 소유권은 상위 `cwist_orm_result_t`에 있습니다.

### `cwist_orm_result_t`
```c
typedef struct cwist_orm_result {
    size_t              column_count;
    size_t              row_count;
    char              **columns;
    cwist_orm_value_t  *cells;
} cwist_orm_result_t;
```
행 우선(row-major) 배치의 타입 결과 집합으로, `(row, column)` 셀은 `cells[row * column_count + column]`에 위치합니다. `cwist_orm_result_free()`로 해제합니다.

## 소켓 전송

### `cwist_db_transfer_sqlite_to_socket`
```c
int cwist_db_transfer_sqlite_to_socket(const char *path);
```
분리된 워커 스레드가 소유하는 `AF_UNIX` 소켓 쌍 뒤에 `path`(또는 `":memory:"`) SQLite 데이터베이스를 엽니다. 양 끝 파일 디스크립터는 close-on-exec로 생성됩니다. 성공 시 호출자 쪽 소켓 파일 디스크립터를 반환하고, 실패 시 `errno`를 설정하고 `-1`을 반환합니다. 이 디스크립터는 데이터베이스 전체 접근 권한과 같으므로 신뢰할 수 없는 프로세스에 전달하지 마세요.

### `cwist_orm_socketpair_cloexec`
```c
int cwist_orm_socketpair_cloexec(int domain, int type, int protocol, int sv[2]);
```
지원 환경에서는 원자적으로 `FD_CLOEXEC`가 설정된 소켓 쌍을 생성합니다(미지원 시 `fcntl` 폴백). 성공 시 `0`, 실패 시 `-1`을 반환합니다.

## 생명주기 및 트랜잭션

### `cwist_orm_open_socket`
```c
cwist_orm_t *cwist_orm_open_socket(int socket_fd);
```
`socket_fd`의 소유권을 넘겨받아 ORM 세션을 생성합니다. 메모리 할당 실패 시 `NULL`을 반환합니다.

### `cwist_orm_close_socket`
```c
void cwist_orm_close_socket(cwist_orm_t *orm);
```
열려 있는 트랜잭션이 있으면 롤백한 뒤 하부 소켓을 닫고 세션 핸들을 해제합니다.

### `cwist_orm_immediate_commit`
```c
void cwist_orm_immediate_commit(bool enable);
```
자동 커밋 모드를 켜거나 끕니다. 기본값은 비활성화이며, 활성화하면 `cwist_orm_insert()`, `cwist_orm_update()`, `cwist_orm_delete()` 및 `cwist_orm_exec()`의 쓰기 문장 뒤에 자동으로 `COMMIT`을 추가합니다.

### `cwist_orm_use_dialect`
```c
void cwist_orm_use_dialect(cwist_orm_t *orm, cwist_orm_dialect_t dialect);
```
`orm` 세션의 쿼리 생성에 사용할 SQL 방언을 설정합니다.

### `cwist_orm_commit`
```c
cwist_error_t cwist_orm_commit(cwist_orm_t *orm);
```
백엔드 워커에 `COMMIT`을 전송합니다. 성공 시 `err_i16 == 0`, `orm`이 `NULL`이면 `CWIST_ERROR_INVALID_PARAM`, 소켓 오류 시 `CWIST_ERROR_IO`, 열린 트랜잭션이 없으면 `CWIST_ERROR_PROTOCOL`을 반환합니다.

### `cwist_orm_rollback`
```c
cwist_error_t cwist_orm_rollback(cwist_orm_t *orm);
```
백엔드 워커에 `ROLLBACK`을 전송합니다. 반환 에러 코드는 `cwist_orm_commit()`과 동일합니다.

## 저수준 SQL

### `cwist_orm_exec`
```c
cwist_error_t cwist_orm_exec(cwist_orm_t *orm, const char *sql);
```
결과 행을 반환하지 않는 SQL 문(`CREATE`, `INSERT`, `UPDATE`, `DELETE`, `BEGIN`, `COMMIT`, `ROLLBACK` 등)을 실행합니다. 성공 시 `err_i16 == 0`, 실패 시 음수 에러 코드(`CWIST_ERROR_IO`, `CWIST_ERROR_PROTOCOL` 등)를 반환합니다.

### `cwist_orm_query`
```c
cwist_error_t cwist_orm_query(cwist_orm_t *orm, const char *sql, cJSON **result);
```
`SELECT` 쿼리를 실행하고 행 객체로 구성된 `cJSON` 배열을 `*result`에 저장합니다(호출자가 `cJSON_Delete()`로 해제). 실패 시 `*result`는 `NULL`로 설정됩니다. 기존 텍스트 기반 타입 변환(정수 형태 문자열을 JSON 숫자로 변환)을 사용하므로, SQLite 컬럼 스토리지 클래스를 그대로 유지하려면 `cwist_orm_query_typed()`를 사용하세요.

## 고수준 CRUD 헬퍼

### `cwist_orm_insert`
```c
cwist_error_t cwist_orm_insert(cwist_orm_t *orm, const char *table, const cJSON *data);
```
`cJSON` 객체 `data`로부터 `INSERT` 문을 생성해 실행합니다. 중첩 객체나 배열은 `cJSON_PrintUnformatted()`로 직렬화됩니다.

### `cwist_orm_update`
```c
cwist_error_t cwist_orm_update(cwist_orm_t *orm, const char *table, const cJSON *data,
                               const char *where_clause);
```
`data`로부터 `UPDATE` 문을 생성해 실행합니다. `where_clause`에는 `WHERE` 키워드를 빼고 작성하며, `NULL`을 전달하면 모든 행을 갱신합니다.

### `cwist_orm_delete`
```c
cwist_error_t cwist_orm_delete(cwist_orm_t *orm, const char *table, const char *where_clause);
```
`table`에서 `where_clause`(`WHERE` 키워드 제외)에 일치하는 행을 삭제합니다. `where_clause`가 `NULL`이면 전체 행을 삭제합니다.

### `cwist_orm_select`
```c
cwist_error_t cwist_orm_select(cwist_orm_t *orm, const char *table, const char *columns,
                               const char *where_clause, cJSON **result);
```
`SELECT columns FROM table [WHERE where_clause]`를 실행하고 결과 `cJSON` 배열을 `*result`에 반환합니다.

## RETURNING 포함 INSERT

### `cwist_orm_insert_r`
```c
#define cwist_orm_insert_r(orm, table, data, returning_col, out) ...
```
`out`의 타입(`int *`, `long *`, `long long *`, `cJSON **`)에 따라 해당 타입의 `RETURNING` 삽입 함수로 분기하는 C11 `_Generic` 매크로입니다.

### 타입별 `RETURNING` 함수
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
`returning_col`은 단일 컬럼 이름을 지정하며 식별자로 인용됩니다(`*`나 컬럼 목록은 허용되지 않습니다). PostgreSQL, MariaDB, Oracle에서는 `RETURNING col` 절을 사용하고, SQLite, MySQL, MSSQL에서는 삽입 후 마지막 삽입 ID 조회 쿼리를 이어서 실행합니다. `cwist_orm_insert_returning_i64()`는 `double`을 거치지 않고 정수 문자열을 직접 파싱해 `2^53`을 넘는 64비트 정수 정밀도를 유지합니다. `cwist_orm_insert_returning_json()`은 단일 `cJSON` 값을 `*out`에 기록하며 호출자가 `cJSON_Delete()`로 해제합니다.

## 단일 스칼라 SELECT

### `cwist_orm_select_one`
```c
#define cwist_orm_select_one(orm, table, column, where, out) ...
```
`SELECT column FROM table [WHERE where] LIMIT 1`을 실행하고 첫 번째 셀을 `out`의 타입(`int *`, `long *`, `long long *`, `double *`, `char **`, `cJSON **`)에 맞게 기록하는 C11 `_Generic` 매크로입니다. `char *`와 `cJSON *` 결과는 호출자가 해제해야 합니다.

### 타입별 단일 스칼라 함수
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
`cwist_orm_select_one_i64()`는 정수 숫자를 직접 `int64_t`로 파싱해 `2^53` 이상의 정밀도를 보존합니다. 인자 오류나 거부된 조건식에는 `CWIST_ERROR_INVALID_PARAM`, 전송 오류에는 `CWIST_ERROR_IO`, 결과 행이 없거나 `int64_t`로 표현할 수 없는 값에는 `CWIST_ERROR_PROTOCOL`을 반환하며 실패 시 `*out`은 변경하지 않습니다.

## 컬럼 타입 보존 결과 집합

### `cwist_orm_query_typed`
```c
cwist_error_t cwist_orm_query_typed(cwist_orm_t *orm, const char *sql,
                                    cwist_orm_result_t **result);
```
`SELECT` 쿼리를 실행해 SQLite 스토리지 클래스가 보존된 셀 집합을 `*result`에 반환합니다(`CWIST_ORM_TYPE_TEXT`는 숫자 문자열이어도 텍스트를 유지하고, `CWIST_ORM_TYPE_INTEGER`는 정확한 64비트 값을 유지하며, `CWIST_ORM_TYPE_NULL`은 빈 문자열과 구분됩니다). 실패 시 `*result = NULL`과 함께 `CWIST_ERROR_INVALID_PARAM`, `CWIST_ERROR_IO`, 또는 `CWIST_ERROR_PROTOCOL`을 반환합니다.

### `cwist_orm_result_free`
```c
void cwist_orm_result_free(cwist_orm_result_t *result);
```
`cwist_orm_query_typed()`가 반환한 결과 집합을 해제합니다. `NULL`을 전달해도 안전합니다.

### `cwist_orm_result_column_index`
```c
size_t cwist_orm_result_column_index(const cwist_orm_result_t *result,
                                     const char *column);
```
`column`과 일치하는 0 기반 컬럼 인덱스를 반환하며, 찾지 못하거나 인자가 `NULL`이면 `result->column_count`를 반환합니다.

### `cwist_orm_result_cell`
```c
const cwist_orm_value_t *cwist_orm_result_cell(const cwist_orm_result_t *result,
                                               size_t row, size_t column);
```
`(row, column)` 셀의 빌린 포인터를 반환합니다. 범위를 벗어나거나 `result`가 `NULL`이면 `NULL`을 반환합니다. 포인터는 `cwist_orm_result_free()` 호출 전까지 유효합니다.

## 예제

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
