# 쿠키 API

*헤더:* `<cwist/net/http/cookie.h>`

요청의 `Cookie` 헤더를 읽고 `Set-Cookie` 응답 헤더를 쓰는 헬퍼입니다. 파싱한 쿠키는
`cwist_query_map`에 저장합니다([쿼리와 URI API](query.md) 참고).

## 쿠키 읽기

### `cwist_cookie_parse`
```c
void cwist_cookie_parse(cwist_query_map *map, const char *header);
```
`name1=value1; name2=value2` 형식의 `Cookie` 헤더 값을 파싱해 각 쌍을 `map`에 저장합니다.
`map`은 `cwist_query_map_create()`로 만든 것이어야 합니다.

* 이름과 값 앞뒤의 공백과 탭은 제거합니다(RFC 6265 5.2절). 이 작업은 큰따옴표를 제거하기 전에 합니다.
* 퍼센트 이스케이프는 `cwist_cookie_decode`로 디코딩하고, 리터럴 `+` 바이트는 그대로 둡니다.
  값을 감싼 큰따옴표는 제거합니다.
* 같은 이름이 여러 번 나오면 브라우저의 쿠키 순서에 맞춰 처음 나온 값을 씁니다.
* `=`가 없는 쌍, 이름이 비어 있는 쌍, 디코딩한 값이 4096바이트에 들어가지 않는 쌍은 건너뜁니다.
* `header`가 `NULL`이거나 비어 있으면, 또는 `map`이 `NULL`이면 아무것도 하지 않습니다.

### `cwist_cookie_get`
```c
const char *cwist_cookie_get(cwist_query_map *map, const char *name);
```
`name`으로 저장된 디코딩된 값을 반환하며, 없으면 `NULL`을 반환합니다. 포인터는 `map`이 소유하며
맵이 파괴될 때까지 유효합니다.

## 쿠키 쓰기

### `cwist_cookie_options`
```c
typedef struct cwist_cookie_options {
    const char *path;
    const char *domain;
    int max_age_seconds;   /* > 0이면 Max-Age를 쓰고, <= 0이면 생략 */
    bool http_only;
    bool secure;
    const char *same_site; /* "Strict", "Lax", "None" 중 하나 */
} cwist_cookie_options;
```
`cwist_cookie_set`에 넘기는 속성입니다. `path`, `domain`, `same_site`는 `NULL`이면 생략하고,
`http_only`와 `secure`는 `true`일 때만 추가합니다.

`max_age_seconds`는 0보다 클 때만 씁니다. 0으로 초기화한 구조체는 세션 쿠키를 만듭니다.
`Max-Age=0`을 내보내려면 `cwist_cookie_delete`를 사용하세요. `same_site`를 지정한다면 `Strict`,
`Lax`, `None` 중 하나여야 합니다. `SameSite=None`에는 `secure`가 필요합니다. 이름에 `__Secure-`
접두사가 붙은 쿠키에도 `secure`가 필요합니다. 이름에 `__Host-` 접두사가 붙은 쿠키는 `secure`가
켜져 있고, `path`가 `/`이며, `domain`이 없어야 합니다.

### `cwist_cookie_set`
```c
int cwist_cookie_set(cwist_http_response *res, const char *name, const char *value,
                     const cwist_cookie_options *opts);
```
`name=<encoded value>; Path=...; Domain=...; Max-Age=...; HttpOnly; Secure; SameSite=...`
형식의 `Set-Cookie` 헤더를 `res`에 추가합니다. 값은 `cwist_cookie_encode`로 인코딩하고, 이름과
속성 문자열은 받은 그대로 씁니다. `value`가 `NULL`이면 빈 값으로 보내고, `opts`가 `NULL`이면
`name=value`만 보냅니다.

성공하면 `0`, 실패하면 `-1`을 반환합니다. `res`나 `name`이 `NULL`일 때, 할당에 실패했을 때,
헤더에 CR이나 LF 문자가 들어 있어 거부되었을 때 실패합니다.

### `cwist_cookie_set_ex`
```c
cwist_error_t cwist_cookie_set_ex(cwist_http_response *res, const char *name, const char *value,
                                  const cwist_cookie_options *opts, const char *expires_http_date,
                                  bool partitioned);
```
`cwist_cookie_set()`처럼 `Set-Cookie` 헤더를 추가하되, 선택적인 RFC 6265 / IMF-fixdate 형식의
`Expires`(`expires_http_date`, `NULL`이면 `Expires` 생략)와 CHIPS `Partitioned` 속성(`partitioned`)을
함께 지정할 수 있습니다. `partitioned`가 `true`이면 CHIPS 규칙에 따라 `opts`가 `NULL`이 아니고
`opts->secure`가 `true`여야 하며, 이를 만족하지 않으면 `res`를 수정하지 않고 실패합니다.

성공하면 `err_i16 == 0`인 `CWIST_ERR_INT16` 오류 구조체를, 검증 실패나 할당 실패 시에는 `-1`을
반환합니다.

### `cwist_cookie_delete`
```c
int cwist_cookie_delete(cwist_http_response *res, const char *name);
```
`Set-Cookie: name=; Path=/; Max-Age=0` 헤더를 추가해 클라이언트가 쿠키를 지우게 합니다. 경로가
`/`로 고정되어 있으므로, 다른 `path`로 설정한 쿠키는 이 헤더와 일치하지 않아 지워지지 않습니다.
성공하면 `0`, 실패하면 `-1`을 반환합니다.

### `cwist_cookie_delete_ex`
```c
int cwist_cookie_delete_ex(cwist_http_response *res, const char *name,
                           const cwist_cookie_options *opts);
```
쿠키를 설정할 때 쓴 `path`, `domain`, 보안 속성을 그대로 사용해 쿠키를 삭제합니다. 내보내는
헤더에는 항상 `Max-Age=0`이 들어갑니다. 성공하면 `0`, 실패하면 `-1`을 반환합니다.

## 인코딩

### `cwist_cookie_encode`
```c
char *cwist_cookie_encode(const char *value);
```
`value`를 퍼센트 인코딩합니다. `A-Z a-z 0-9 - _ . ~` 문자는 그대로 두고, 나머지 바이트는 모두
대문자 16진수를 쓴 `%XX`로 바꿉니다(공백은 `%20`). 힙에 할당한 문자열을 반환하며 호출자가
`cwist_free()`로 해제합니다. `value`가 `NULL`이거나 할당에 실패하면 `NULL`을 반환합니다.

### `cwist_cookie_decode`
```c
int cwist_cookie_decode(const char *in, char *out, size_t out_len);
```
`in`을 디코딩해 크기가 `out_len`인 호출자 버퍼 `out`에 씁니다. `%XX` 시퀀스는 16진수의 대소문자와
관계없이 해당 바이트로 바꿉니다. 리터럴 `+` 바이트는 그대로 둡니다. 뒤에 16진수 두 자리가 오지
않는 `%`는 바꾸지 않고 복사합니다.

끝의 `\0`을 빼고 쓴 바이트 수를 반환합니다. 인자가 `NULL`이거나, `out_len`이 `0`이거나, 결과가
끝의 `\0`까지 포함해 `out`에 들어가지 않으면 `-1`을 반환합니다.

## 예제

요청에서 쿠키를 읽고 응답에 쿠키를 설정합니다.

```c
static void handle_login(cwist_http_request *req, cwist_http_response *res) {
    cwist_query_map *cookies = cwist_query_map_create();
    cwist_cookie_parse(cookies, cwist_http_header_get(req->headers, "Cookie"));
    const char *theme = cwist_cookie_get(cookies, "theme");  /* 없으면 NULL */
    (void)theme;
    cwist_query_map_destroy(cookies);

    cwist_cookie_options opts = {
        .path = "/",
        .max_age_seconds = 3600,
        .http_only = true,
        .secure = true,
        .same_site = "Lax",
    };
    cwist_cookie_set(res, "session_id", "abc 123", &opts);
    /* Set-Cookie: session_id=abc%20123; Path=/; Max-Age=3600; HttpOnly; Secure; SameSite=Lax */
}
```

각 함수의 입력과 출력은 `tests/test_cookie.c`에서 확인할 수 있습니다.
