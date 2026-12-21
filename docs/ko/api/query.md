# 쿼리와 URI API

*헤더:* `<cwist/net/http/query.h>`

`liburiparser`를 사용하는 고급 쿼리 문자열 파서입니다.

### `cwist_query_map_parse`
```c
void cwist_query_map_parse(cwist_query_map *map, const char *raw_query);
```
쿼리 문자열(예: `a=1&b=2`)을 `liburiparser`로 파싱해 맵에 넣습니다.

### `cwist_query_map_get`
```c
const char *cwist_query_map_get(cwist_query_map *map, const char *key);
```
SipHash 기반으로 쿼리 파라미터 값을 평균 O(1) 시간에 가져오며, 키가 반복될 때는 마지막 값을 반환합니다.

### `cwist_query_map_get_all`
```c
size_t cwist_query_map_get_all(cwist_query_map *map, const char *key, const char **out_values,
                               size_t max_values);
```
`key`에 저장된 모든 값을 파싱 순서대로 조회합니다. `out_values`가 `NULL`이 아니면 최대 `max_values`개의 빌린 값 포인터를 `out_values`에 기록하며, 포인터의 소유권은 `map`에 남습니다. 항상 `key`와 일치하는 전체 값 개수(`max_values`를 초과할 수 있음)를 반환하며, 키가 없거나 인자가 잘못되면 `0`을 반환합니다.
