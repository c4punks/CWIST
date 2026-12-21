# JSON Builder API

The JSON Builder provides a lightweight way to construct JSON strings without the overhead of a full DOM parser.

## Keys

Every `add_*` and `begin_*` call takes a `key`. Inside an object the key is
required: a `NULL` key there makes the builder fail. Inside an array, and for
the outermost value, the key is ignored. The builder also fails when an end
call does not match the open container, or past 256 nested containers.

## Functions

### `cwist_json_builder_create`
```c
cwist_json_builder *cwist_json_builder_create(void);
```

### `cwist_json_begin_object` / `cwist_json_end_object`
Starts and ends a JSON object `{ ... }`.

### `cwist_json_begin_object_key`
```c
void cwist_json_begin_object_key(cwist_json_builder *b, const char *key);
```
Starts a JSON object as the value of member `key` inside an object, written as
`"key": {`. Close it with `cwist_json_end_object()`. A NULL `key` behaves like
`cwist_json_begin_object()`.

### `cwist_json_add_string`
Adds a key-value pair where the value is a string.
```c
void cwist_json_add_string(cwist_json_builder *b, const char *key, const char *value);
```

### `cwist_json_add_int`
Adds a key-value pair where the value is an integer.
```c
void cwist_json_add_int(cwist_json_builder *b, const char *key, int value);
```

### `cwist_json_add_bool`
Adds a key-value pair where the value is a boolean.
```c
void cwist_json_add_bool(cwist_json_builder *b, const char *key, bool value);
```

### `cwist_json_add_null`
Adds a key-value pair where the value is null.
```c
void cwist_json_add_null(cwist_json_builder *b, const char *key);
```

### `cwist_json_add_int64`
Adds a signed 64-bit integer value formatted in base 10. Returns `CWIST_SUCCESS` on success, or an error on invalid input or allocation failure.
```c
cwist_error_t cwist_json_add_int64(cwist_json_builder *b, const char *key, int64_t val);
```

### `cwist_json_add_uint64`
Adds an unsigned 64-bit integer value formatted in base 10. Returns `CWIST_SUCCESS` on success, or an error on invalid input or allocation failure.
```c
cwist_error_t cwist_json_add_uint64(cwist_json_builder *b, const char *key, uint64_t val);
```

### `cwist_json_add_double`
Adds a finite IEEE-754 `double` value. Non-finite values (`NaN`, `+Inf`, `-Inf`) are rejected with `CWIST_ERROR_INVALID_PARAM` without corrupting the builder state. Returns `CWIST_SUCCESS` on success, or an error on invalid input or allocation failure.
```c
cwist_error_t cwist_json_add_double(cwist_json_builder *b, const char *key, double val);
```

### `cwist_json_add_raw`
Adds a pre-serialized JSON value (`raw_json`, such as an object, array, or primitive) verbatim. `NULL` or blank `raw_json` is rejected with `CWIST_ERROR_INVALID_PARAM` without corrupting the builder state. Returns `CWIST_SUCCESS` on success, or an error on invalid input or allocation failure.
```c
cwist_error_t cwist_json_add_raw(cwist_json_builder *b, const char *key, const char *raw_json);
```

### `cwist_json_begin_array` / `cwist_json_end_array`
Starts and ends a JSON array `[ ... ]`. If `key` is provided, it's added as `"key": [`.
```c
void cwist_json_begin_array(cwist_json_builder *b, const char *key);
void cwist_json_end_array(cwist_json_builder *b);
```

### `cwist_json_get_raw`
Returns the constructed JSON string as a `const char *`.
```c
const char *cwist_json_get_raw(cwist_json_builder *b);
```
- **Ownership:** The string is owned by the builder and remains valid until the builder is destroyed. Do NOT free this pointer.
- **Failure:** Returns NULL if any earlier call failed (an allocation failure, a missing key inside an object, or an end that does not match), and while a container is still open. A failed builder ignores later calls, so text that is not JSON is never returned.

### `cwist_json_builder_destroy`
```c
void cwist_json_builder_destroy(cwist_json_builder *b);
```
Frees all memory owned by the builder, including the internal buffer returned by `cwist_json_get_raw`. Must be called once when the builder is no longer needed.

## Example
```c
cwist_json_builder *jb = cwist_json_builder_create();
cwist_json_begin_object(jb);
cwist_json_add_string(jb, "status", "success");
cwist_json_add_int(jb, "code", 200);
cwist_json_end_object(jb);

printf("%s\n", cwist_json_get_raw(jb));

cwist_json_builder_destroy(jb);
```

