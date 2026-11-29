#include <cwist/net/http/query.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void assert_value(cwist_query_map *map, const char *key, const char *expected) {
    const char *value = cwist_query_map_get(map, key);
    assert(value != NULL);
    assert(strcmp(value, expected) == 0);
}

int main(void) {
    cwist_query_map *map = cwist_query_map_create();
    assert(map != NULL);
    assert(cwist_query_map_parse_checked(
               map, "a=1&b=hello+world&encoded=%32%30&dup=first&dup=second&empty=&novalue&"
                    "bad=%ZZ&bad2=%") == 0);
    assert_value(map, "a", "1");
    assert_value(map, "b", "hello world");
    assert_value(map, "encoded", "20");
    assert_value(map, "dup", "second");
    assert_value(map, "empty", "");
    assert_value(map, "novalue", "");
    assert_value(map, "bad", "%ZZ");
    assert_value(map, "bad2", "%");
    assert(map->count == 8);

    assert(cwist_query_map_parse_checked(map, "reset=ok") == 0);
    assert_value(map, "reset", "ok");
    assert(cwist_query_map_parse_checked(map, "invalid=%00") == -1);
    assert(map->count == 0);
    assert(cwist_query_map_get(map, "a") == NULL);

    cwist_query_map_set(map, "public", "api");
    assert_value(map, "public", "api");
    cwist_query_map_set(map, "public", "updated");
    assert_value(map, "public", "updated");

    cwist_query_map_destroy(map);
    puts("test_query: decoding, duplicate keys, and failure cleanup passed");
    return 0;
}
