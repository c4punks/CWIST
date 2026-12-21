/**
 * @file query.h
 * @brief Query string parser and map.
 */

#ifndef __CWIST_QUERY_H__
#define __CWIST_QUERY_H__

#include <stdint.h>
#include <stddef.h>

typedef struct cwist_query_bucket {
    char *key;
    char *value;
    struct cwist_query_bucket *next;
} cwist_query_bucket;

typedef struct cwist_query_map {
    cwist_query_bucket **buckets;
    size_t size; /**< Bucket count; doubles when count exceeds 3/4 of it. */
    uint8_t seed[16];
    void *arena;
    size_t count; /**< Number of entries. */
} cwist_query_map;

/** @name Lifecycle */
/** @{ */

/**
 * @brief Create a new query map.
 */
cwist_query_map *cwist_query_map_create(void);
cwist_query_map *cwist_query_map_create_in_arena(void *arena);

/**
 * @brief Destroy a query map.
 */
void cwist_query_map_destroy(cwist_query_map *map);

/** @} */

/** @name Parsing */
/** @{ */

/**
 * @brief Parse raw query strings (e.g., "a=1&b=2") into the map.
 */
void cwist_query_map_parse(cwist_query_map *map, const char *raw_query);

/**
 * @brief Parse raw query strings and report decoding errors.
 *
 * Rejects decoded NUL bytes (%00) in parameter names or values.
 *
 * @param map Destination query map.
 * @param raw_query Raw query string.
 * @return 0 on success, -1 if an encoded NUL or allocation error was encountered.
 */
int cwist_query_map_parse_checked(cwist_query_map *map, const char *raw_query);

/**
 * @brief Clear all entries.
 */
void cwist_query_map_clear(cwist_query_map *map);

/** @} */

/** @name Access */
/** @{ */

/**
 * @brief Get a value by key (last value when a key repeats).
 */
const char *cwist_query_map_get(cwist_query_map *map, const char *key);

/**
 * @brief Retrieve all values stored for a key in parse order.
 *
 * Writes up to @p max_values pointers into @p out_values (when non-NULL) and
 * returns the total number of values stored for @p key (which may exceed
 * @p max_values). Returned pointers are borrowed from @p map.
 *
 * @param map        Query map to search.
 * @param key        Decoded key to retrieve.
 * @param out_values Optional output array of borrowed value pointers.
 * @param max_values Capacity of @p out_values; ignored when @p out_values is NULL.
 * @return Total number of values matching @p key, or 0 if absent/invalid.
 */
size_t cwist_query_map_get_all(cwist_query_map *map, const char *key, const char **out_values,
                               size_t max_values);

/**
 * @brief Set a key-value pair.
 */
void cwist_query_map_set(cwist_query_map *map, const char *key, const char *value);

/**
 * @brief Delete a key from the map.
 */
void cwist_query_map_delete(cwist_query_map *map, const char *key);

/**
 * @brief Iterator callback signature.
 */
typedef void (*cwist_query_map_iter_func)(const char *key, const char *value, void *ctx);

/**
 * @brief Iterate over all key-value pairs in the map.
 */
void cwist_query_map_foreach(cwist_query_map *map, cwist_query_map_iter_func cb, void *ctx);

/** @} */

#endif
