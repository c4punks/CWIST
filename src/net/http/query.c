#define _POSIX_C_SOURCE 200809L
#include <cwist/net/http/query.h>
#include <cwist/core/siphash/siphash.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/arena.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdio.h>

/**
 * @file query.c
 * @brief Hash-map based storage and parsing helpers for URL query parameters.
 */

#define CWIST_QUERY_MAP_DEFAULT_SIZE 16

/**
 * @brief Duplicate a string using the map's allocator.
 * @param arena Memory arena to allocate from, or NULL to use heap allocation.
 * @param str Source string; NULL yields NULL.
 * @return Newly allocated copy owned by the arena or heap, or NULL on failure.
 */
/* Arena maps carve from the request arena, which is a fixed 8 KiB
 * generation: a query of a few KiB used to exhaust it, and every later
 * key/value was dropped silently. Allocations now fall back to the heap,
 * and every release path frees whatever the arena does not own. */
static void *query_alloc(void *arena, size_t size) {
    if (arena) {
        void *p = cwist_arena_alloc((cwist_arena_t *)arena, size);
        if (p) return p;
    }
    return cwist_alloc(size);
}

static void query_release(void *arena, void *ptr) {
    if (!ptr) return;
    if (arena && cwist_arena_owns((cwist_arena_t *)arena, ptr)) return;
    cwist_free(ptr);
}

static char *query_strdup(void *arena, const char *str) {
    if (!str) return NULL;
    size_t len = strlen(str);
    char *copy = (char *)query_alloc(arena, len + 1);
    if (copy) memcpy(copy, str, len + 1);
    return copy;
}

/**
 * @brief Allocate a query map and seed its SipHash key material.
 * @return Newly allocated map, or NULL when memory allocation fails.
 */
cwist_query_map *cwist_query_map_create(void) {
    return cwist_query_map_create_in_arena(NULL);
}

/**
 * @brief Allocate a query map within a memory arena to avoid GC/heap allocations.
 */
cwist_query_map *cwist_query_map_create_in_arena(void *arena) {
    cwist_query_map *map = (cwist_query_map *)query_alloc(arena, sizeof(cwist_query_map));
    if (!map) return NULL;
    map->size = CWIST_QUERY_MAP_DEFAULT_SIZE;
    map->buckets =
        (cwist_query_bucket **)query_alloc(arena, map->size * sizeof(cwist_query_bucket *));
    if (!map->buckets) {
        query_release(arena, map);
        return NULL;
    }
    memset(map->buckets, 0, map->size * sizeof(cwist_query_bucket *));
    map->arena = arena;
    map->count = 0;
    cwist_generate_hash_seed(map->seed);
    return map;
}

/**
 * @brief Release every bucket node and the map container itself.
 * @param map Query map to destroy.
 */
void cwist_query_map_destroy(cwist_query_map *map) {
    if (!map) return;
    void *arena = map->arena;
    cwist_query_map_clear(map);
    query_release(arena, map->buckets);
    query_release(arena, map);
}

/**
 * @brief Remove every key/value pair while keeping the bucket array allocated.
 * @param map Query map to clear in-place.
 */
void cwist_query_map_clear(cwist_query_map *map) {
    if (!map) return;
    for (size_t i = 0; i < map->size; i++) {
        cwist_query_bucket *curr = map->buckets[i];
        while (curr) {
            cwist_query_bucket *next = curr->next;
            query_release(map->arena, curr->key);
            query_release(map->arena, curr->value);
            query_release(map->arena, curr);
            curr = next;
        }
        map->buckets[i] = NULL;
    }
    map->count = 0;
}

/**
 * @brief Double the bucket array once the load factor passes 3/4.
 *
 * The map used to keep its initial 16 buckets forever, so a request with
 * hundreds of parameters walked chains of dozens of nodes on every lookup.
 * Nodes are relinked, not copied; on allocation failure the map keeps its
 * current size and stays correct, only slower.
 */
static inline size_t query_bucket_index(uint64_t hash, size_t size) {
    return ((size & (size - 1)) == 0) ? (size_t)(hash & (size - 1)) : (size_t)(hash % size);
}

static void query_map_grow(cwist_query_map *map) {
    if (map->size && map->count + 1 <= map->size - map->size / 4) return;
    size_t new_size = map->size ? map->size * 2 : CWIST_QUERY_MAP_DEFAULT_SIZE;
    if (new_size <= map->size || new_size > SIZE_MAX / sizeof(cwist_query_bucket *)) return;
    cwist_query_bucket **buckets =
        (cwist_query_bucket **)query_alloc(map->arena, new_size * sizeof(cwist_query_bucket *));
    if (!buckets) return;
    memset(buckets, 0, new_size * sizeof(cwist_query_bucket *));
    for (size_t i = 0; i < map->size; i++) {
        cwist_query_bucket *curr = map->buckets[i];
        while (curr) {
            cwist_query_bucket *next = curr->next;
            size_t index =
                query_bucket_index(siphash24(curr->key, strlen(curr->key), map->seed), new_size);
            curr->next = buckets[index];
            buckets[index] = curr;
            curr = next;
        }
    }
    /* Reverse each bucket once so relative insertion order is preserved across
     * rehashes (keeping multi-value order and last-value-wins get() stable). */
    for (size_t i = 0; i < new_size; i++) {
        cwist_query_bucket *prev = NULL;
        cwist_query_bucket *curr = buckets[i];
        while (curr) {
            cwist_query_bucket *next = curr->next;
            curr->next = prev;
            prev = curr;
            curr = next;
        }
        buckets[i] = prev;
    }
    query_release(map->arena, map->buckets);
    map->buckets = buckets;
    map->size = new_size;
}

/**
 * @brief Append a decoded query parameter, preserving duplicate keys in order.
 * @param map Query map that owns the entry storage.
 * @param key Decoded query-string key.
 * @param value Decoded query-string value.
 * @return 0 on success, -1 on invalid arguments or allocation failure.
 */
static int query_map_append_checked(cwist_query_map *map, const char *key, const char *value) {
    if (!map || !key || !value) return -1;
    if (!map->size) {
        query_map_grow(map);
        if (!map->size) return -1;
    }

    uint64_t hash = siphash24(key, strlen(key), map->seed);
    size_t index = query_bucket_index(hash, map->size);

    /* Because duplicates are prepended at the bucket head, a repeated key hits
     * on the first node in O(1) instead of scanning an entire duplicate chain. */
    bool seen_key = false;
    for (cwist_query_bucket *curr = map->buckets[index]; curr; curr = curr->next) {
        if (strcmp(curr->key, key) == 0) {
            seen_key = true;
            break;
        }
    }

    if (!seen_key && map->count + 1 > map->size - map->size / 4) {
        query_map_grow(map);
        index = query_bucket_index(hash, map->size);
    }

    cwist_query_bucket *node =
        (cwist_query_bucket *)query_alloc(map->arena, sizeof(cwist_query_bucket));
    if (!node) return -1;
    node->key = query_strdup(map->arena, key);
    node->value = query_strdup(map->arena, value);
    if (!node->key || !node->value) {
        query_release(map->arena, node->key);
        query_release(map->arena, node->value);
        query_release(map->arena, node);
        return -1;
    }
    node->next = map->buckets[index];
    map->buckets[index] = node;
    if (!seen_key) map->count++;
    return 0;
}

/**
 * @brief Insert or replace a decoded query parameter in the map.
 * @param map Query map that owns the entry storage.
 * @param key Decoded query-string key.
 * @param value Decoded query-string value.
 */
static int query_map_set_checked(cwist_query_map *map, const char *key, const char *value) {
    if (!map || !key || !value) return -1;
    if (!map->size) {
        query_map_grow(map);
        if (!map->size) return -1;
    }

    uint64_t hash = siphash24(key, strlen(key), map->seed);
    size_t index = query_bucket_index(hash, map->size);

    cwist_query_bucket *curr = map->buckets[index];
    while (curr) {
        if (strcmp(curr->key, key) == 0) {
            char *copy = query_strdup(map->arena, value);
            if (!copy) return -1;
            query_release(map->arena, curr->value);
            curr->value = copy;
            /* Collapse any subsequent duplicate entries for this key. */
            cwist_query_bucket *prev = curr;
            cwist_query_bucket *scan = curr->next;
            while (scan) {
                cwist_query_bucket *next = scan->next;
                if (strcmp(scan->key, key) == 0) {
                    prev->next = next;
                    query_release(map->arena, scan->key);
                    query_release(map->arena, scan->value);
                    query_release(map->arena, scan);
                } else {
                    prev = scan;
                }
                scan = next;
            }
            return 0;
        }
        curr = curr->next;
    }

    if (map->count + 1 > map->size - map->size / 4) {
        query_map_grow(map);
        index = query_bucket_index(hash, map->size);
    }
    cwist_query_bucket *node =
        (cwist_query_bucket *)query_alloc(map->arena, sizeof(cwist_query_bucket));
    if (!node) return -1;
    node->key = query_strdup(map->arena, key);
    node->value = query_strdup(map->arena, value);
    if (!node->key || !node->value) {
        query_release(map->arena, node->key);
        query_release(map->arena, node->value);
        query_release(map->arena, node);
        return -1;
    }
    node->next = map->buckets[index];
    map->buckets[index] = node;
    map->count++;
    return 0;
}

void cwist_query_map_set(cwist_query_map *map, const char *key, const char *value) {
    (void)query_map_set_checked(map, key, value);
}

/**
 * @brief Look up a decoded query parameter by key (last value wins).
 * @param map Query map to search.
 * @param key Decoded key to retrieve.
 * @return Stored value, or NULL when the key is absent.
 */
const char *cwist_query_map_get(cwist_query_map *map, const char *key) {
    if (!map || !key || !map->size) return NULL;

    uint64_t hash = siphash24(key, strlen(key), map->seed);
    size_t index = query_bucket_index(hash, map->size);

    cwist_query_bucket *curr = map->buckets[index];
    while (curr) {
        if (strcmp(curr->key, key) == 0) {
            return curr->value;
        }
        curr = curr->next;
    }
    return NULL;
}

/**
 * @brief Retrieve all decoded values stored for a query parameter in parse order.
 * @param map        Query map to search.
 * @param key        Decoded key to retrieve.
 * @param out_values Optional array receiving borrowed value pointers.
 * @param max_values Maximum number of pointers to write into @p out_values.
 * @return Total number of values stored for @p key.
 */
size_t cwist_query_map_get_all(cwist_query_map *map, const char *key, const char **out_values,
                               size_t max_values) {
    if (!map || !key || !map->size) return 0;

    uint64_t hash = siphash24(key, strlen(key), map->seed);
    size_t index = query_bucket_index(hash, map->size);

    size_t total = 0;
    for (cwist_query_bucket *curr = map->buckets[index]; curr; curr = curr->next) {
        if (strcmp(curr->key, key) == 0) {
            total++;
        }
    }
    if (out_values && max_values > 0 && total > 0) {
        size_t seen = 0;
        for (cwist_query_bucket *curr = map->buckets[index]; curr; curr = curr->next) {
            if (strcmp(curr->key, key) == 0) {
                size_t pos = total - 1 - seen;
                if (pos < max_values) {
                    out_values[pos] = curr->value;
                }
                seen++;
            }
        }
    }
    return total;
}

/**
 * @brief Remove all entries for a key from the map if present.
 * @param map Query map to modify; NULL is a no-op.
 * @param key Key to delete; NULL is a no-op.
 * @retval In heap-managed maps the node and its strings are freed.
 * @retval In arena-managed maps the node is only unlinked; storage is reclaimed with the arena.
 *        (Nothing is freed.)
 */
void cwist_query_map_delete(cwist_query_map *map, const char *key) {
    if (!map || !key || !map->size) return;
    uint64_t hash = siphash24(key, strlen(key), map->seed);
    size_t index = query_bucket_index(hash, map->size);

    cwist_query_bucket *curr = map->buckets[index];
    cwist_query_bucket *prev = NULL;
    bool removed = false;
    while (curr) {
        cwist_query_bucket *next = curr->next;
        if (strcmp(curr->key, key) == 0) {
            if (prev) {
                prev->next = next;
            } else {
                map->buckets[index] = next;
            }
            query_release(map->arena, curr->key);
            query_release(map->arena, curr->value);
            query_release(map->arena, curr);
            removed = true;
        } else {
            prev = curr;
        }
        curr = next;
    }
    if (removed && map->count > 0) map->count--;
}

/**
 * @brief Invoke a callback for every key/value pair stored in the map.
 * @param map Query map to iterate; NULL is a no-op.
 * @param cb Callback invoked as cb(key, value, ctx) for each entry; NULL is a no-op.
 * @param ctx Opaque pointer forwarded to the callback for each entry.
 * @note Iteration order is bucket order and is not sorted.
 */
void cwist_query_map_foreach(cwist_query_map *map, cwist_query_map_iter_func cb, void *ctx) {
    if (!map || !cb) return;
    for (size_t i = 0; i < map->size; i++) {
        cwist_query_bucket *curr = map->buckets[i];
        while (curr) {
            cwist_query_bucket *next = curr->next;
            cb(curr->key, curr->value, ctx);
            curr = next;
        }
    }
}

/* Dual hex nibble LUTs for URL percent-decoding. Invalid bytes map to -1,
 * so (hi | lo) < 0 whenever either nibble is non-hex (keeping invalid %XY
 * literal), (hi | lo) == 0 for encoded NUL (%00), and > 0 for decoded bytes. */
static const short url_decode_hi[256] = {
     -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,
     -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,
     -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,
      0,  16,  32,  48,  64,  80,  96, 112, 128, 144,  -1,  -1,  -1,  -1,  -1,  -1,
     -1, 160, 176, 192, 208, 224, 240,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,
     -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,
     -1, 160, 176, 192, 208, 224, 240,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,
     -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,
     -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,
     -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,
     -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,
     -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,
     -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,
     -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,
     -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,
     -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,
};

static const short url_decode_lo[256] = {
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
     0,  1,  2,  3,  4,  5,  6,  7,  8,  9, -1, -1, -1, -1, -1, -1,
    -1, 10, 11, 12, 13, 14, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, 10, 11, 12, 13, 14, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
};

/**
 * @brief Decode a URL-encoded component in place with '+' -> space semantics.
 *        Invalid percent escapes remain literal; an encoded NUL is rejected.
 */
static char *url_decode_in_place(char *src) {
    char *out = src;
    char *start = src;
    while (*src) {
        if (*src == '+') {
            *out++ = ' ';
            src++;
        } else if (*src == '%' && src[1] != '\0') {
            int val = url_decode_hi[(unsigned char)src[1]] |
                      url_decode_lo[(unsigned char)src[2]];
            if (val == 0) return NULL;
            if (val > 0) {
                *out++ = (char)val;
                src += 3;
            } else {
                *out++ = *src++;
            }
        } else {
            *out++ = *src++;
        }
    }
    *out = '\0';
    return start;
}

/**
 * @brief Parse a raw `a=1&b=2` query string into the existing map, reporting errors.
 * @param map Destination map that receives decoded keys and values.
 * @param raw_query Raw query substring without the leading question mark.
 * @return 0 on success, -1 if an encoded NUL or allocation failure was encountered.
 *
 * An encoded NUL fails the whole query on purpose (#753, #1590), not only the
 * pair that carries it: the HTTP parser answers 400, so this server never
 * sees a different query than an upstream that receives the raw one.
 */
static bool query_has_encoded_nul_len(const char *raw_query, size_t len) {
    const char *p = raw_query;
    const char *end = raw_query + len;
    while (p + 2 < end) {
        const char *pct = memchr(p, '%', (size_t)(end - p - 2));
        if (!pct) return false;
        if (pct[1] == '0' && pct[2] == '0') return true;
        p = pct + 1;
    }
    return false;
}

int cwist_query_map_parse_checked(cwist_query_map *map, const char *raw_query) {
    if (!map || !raw_query || raw_query[0] == '\0') return 0;
    size_t raw_len = strlen(raw_query);
    if (query_has_encoded_nul_len(raw_query, raw_len)) {
        cwist_query_map_clear(map);
        return -1;
    }

    char *buffer = (char *)query_alloc(map->arena, raw_len + 1);
    if (!buffer) return -1;
    memcpy(buffer, raw_query, raw_len + 1);

    int status = 0;
    char *seg = buffer;
    char *end = buffer + raw_len;
    while (seg < end) {
        char *amp = memchr(seg, '&', (size_t)(end - seg));
        char *seg_end = amp ? amp : end;
        if (amp) *amp = '\0';

        char *token = seg;
        seg = seg_end + (amp ? 1 : 0);
        if (seg_end == token) continue;

        char *eq = memchr(token, '=', (size_t)(seg_end - token));
        char *value = eq ? eq + 1 : seg_end;
        if (eq) *eq = '\0';

        char *key = url_decode_in_place(token);
        value = url_decode_in_place(value);
        if (!key || !value || query_map_append_checked(map, key, value) != 0) {
            status = -1;
            break;
        }
    }

    query_release(map->arena, buffer);
    if (status != 0) cwist_query_map_clear(map);
    return status;
}

void cwist_query_map_parse(cwist_query_map *map, const char *raw_query) {
    (void)cwist_query_map_parse_checked(map, raw_query);
}
