# JSON 빌더 API

JSON 빌더를 쓰면 완전한 DOM 파서의 오버헤드 없이 JSON 문자열을 가볍게 만들 수 있습니다.

## 키

모든 `add_*`, `begin_*` 호출은 `key`를 받습니다. 객체 안에서는 키가 반드시 있어야 하며, 키가 `NULL`이면
빌더가 실패 상태가 됩니다. 배열 안과 가장 바깥 값에서는 키를 무시합니다. 끝내는 호출이 열려 있는
컨테이너와 맞지 않을 때, 그리고 컨테이너가 256단계를 넘게 중첩될 때도 빌더가 실패 상태가 됩니다.

## 함수

### `cwist_json_builder_create`
```c
cwist_json_builder *cwist_json_builder_create(void);
```

### `cwist_json_begin_object` / `cwist_json_end_object`
JSON 객체 `{ ... }`를 시작하고 끝냅니다.

### `cwist_json_begin_object_key`
```c
void cwist_json_begin_object_key(cwist_json_builder *b, const char *key);
```
객체 안에서 멤버 `key`의 값이 되는 JSON 객체를 시작하며, `"key": {` 형태로 씁니다.
`cwist_json_end_object()`로 닫습니다. `key`가 NULL이면 `cwist_json_begin_object()`와 똑같이
동작합니다.

### `cwist_json_add_string`
값이 문자열인 키-값 쌍을 추가합니다.
```c
void cwist_json_add_string(cwist_json_builder *b, const char *key, const char *value);
```

### `cwist_json_add_int`
값이 정수인 키-값 쌍을 추가합니다.
```c
void cwist_json_add_int(cwist_json_builder *b, const char *key, int value);
```

### `cwist_json_add_bool`
값이 불리언인 키-값 쌍을 추가합니다.
```c
void cwist_json_add_bool(cwist_json_builder *b, const char *key, bool value);
```

### `cwist_json_add_null`
값이 null인 키-값 쌍을 추가합니다.
```c
void cwist_json_add_null(cwist_json_builder *b, const char *key);
```

### `cwist_json_add_int64`
부호 있는 64비트 정수를 10진수로 직렬화해 추가합니다. 성공하면 `CWIST_SUCCESS`, 잘못된 입력이나 메모리 할당 실패 시 에러를 반환합니다.
```c
cwist_error_t cwist_json_add_int64(cwist_json_builder *b, const char *key, int64_t val);
```

### `cwist_json_add_uint64`
부호 없는 64비트 정수를 10진수로 직렬화해 추가합니다. 성공하면 `CWIST_SUCCESS`, 잘못된 입력이나 메모리 할당 실패 시 에러를 반환합니다.
```c
cwist_error_t cwist_json_add_uint64(cwist_json_builder *b, const char *key, uint64_t val);
```

### `cwist_json_add_double`
유한한 IEEE-754 `double` 값을 추가합니다. 유한하지 않은 값(`NaN`, `+Inf`, `-Inf`)은 빌더 상태를 망가뜨리지 않고 `CWIST_ERROR_INVALID_PARAM`으로 거부합니다. 성공하면 `CWIST_SUCCESS`, 잘못된 입력이나 메모리 할당 실패 시 에러를 반환합니다.
```c
cwist_error_t cwist_json_add_double(cwist_json_builder *b, const char *key, double val);
```

### `cwist_json_add_raw`
이미 직렬화된 JSON 값(`raw_json`, 예: 객체, 배열, 기본형)을 그대로 추가합니다. `raw_json`이 `NULL`이거나 비어 있으면 빌더 상태를 망가뜨리지 않고 `CWIST_ERROR_INVALID_PARAM`으로 거부합니다. 성공하면 `CWIST_SUCCESS`, 잘못된 입력이나 메모리 할당 실패 시 에러를 반환합니다.
```c
cwist_error_t cwist_json_add_raw(cwist_json_builder *b, const char *key, const char *raw_json);
```

### `cwist_json_begin_array` / `cwist_json_end_array`
JSON 배열 `[ ... ]`을 시작하고 끝냅니다. `key`를 넘기면 `"key": [` 형태로 추가합니다.
```c
void cwist_json_begin_array(cwist_json_builder *b, const char *key);
void cwist_json_end_array(cwist_json_builder *b);
```

### `cwist_json_get_raw`
완성된 JSON 문자열을 `const char *`로 반환합니다.
```c
const char *cwist_json_get_raw(cwist_json_builder *b);
```
- **소유권:** 문자열은 빌더가 소유하며 빌더가 파괴될 때까지 유효합니다. 이 포인터를 해제하면 안 됩니다.
- **실패:** 앞선 호출이 하나라도 실패했다면(할당 실패, 객체 안에서 키 누락, 열린 컨테이너와 맞지 않는 끝내기 호출) NULL을 반환하며, 컨테이너가 아직 열려 있을 때도 NULL을 반환합니다. 실패한 빌더는 이후 호출을 무시하므로, JSON이 아닌 텍스트를 반환하는 일은 없습니다.

### `cwist_json_builder_destroy`
```c
void cwist_json_builder_destroy(cwist_json_builder *b);
```
`cwist_json_get_raw`가 반환한 내부 버퍼를 포함해 빌더가 소유한 메모리를 모두 해제합니다. 빌더를 더 쓰지 않게 되면 반드시 한 번 호출해야 합니다.

## 예제
```c
cwist_json_builder *jb = cwist_json_builder_create();
cwist_json_begin_object(jb);
cwist_json_add_string(jb, "status", "success");
cwist_json_add_int(jb, "code", 200);
cwist_json_end_object(jb);

printf("%s\n", cwist_json_get_raw(jb));

cwist_json_builder_destroy(jb);
```

