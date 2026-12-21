# Query & URI API

*Header:* `<cwist/net/http/query.h>`

Advanced query string parsing using `liburiparser`.

### `cwist_query_map_parse`
```c
void cwist_query_map_parse(cwist_query_map *map, const char *raw_query);
```
Parses a query string (e.g., `a=1&b=2`) into the map using `liburiparser`.

### `cwist_query_map_get`
```c
const char *cwist_query_map_get(cwist_query_map *map, const char *key);
```
Retrieves a query parameter value in O(1) average time (SipHash), returning the last value when a key repeats.

### `cwist_query_map_get_all`
```c
size_t cwist_query_map_get_all(cwist_query_map *map, const char *key, const char **out_values,
                               size_t max_values);
```
Retrieves all values stored for `key` in parse order. When `out_values` is non-`NULL`, writes up to `max_values` borrowed value pointers into `out_values` (pointers remain owned by `map`). Always returns the total number of values matching `key` (which may exceed `max_values`), or `0` if absent or invalid.
