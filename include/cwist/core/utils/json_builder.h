/**
 * @file json_builder.h
 * @brief Simple JSON string builder utility.
 */

#ifndef __CWIST_JSON_BUILDER_H__
#define __CWIST_JSON_BUILDER_H__

#include <cwist/core/sstring/sstring.h>
#include <cwist/sys/err/cwist_err.h>
#include <stdbool.h>
#include <stdint.h>

/**
 * @brief Simple JSON string builder utility.
 *
 * Usage:
 * @code
 * cwist_json_builder *jb = cwist_json_builder_create();
 * cwist_json_begin_object(jb);
 * cwist_json_add_string(jb, "message", "Hello");
 * cwist_json_add_int(jb, "code", 200);
 * cwist_json_begin_object_key(jb, "user");
 * cwist_json_add_string(jb, "name", "alice");
 * cwist_json_end_object(jb);
 * cwist_json_end_object(jb);
 * const char *json = cwist_json_get_raw(jb); // NULL if an append failed
 * // {"message":"Hello","code":200,"user":{"name":"alice"}}
 * cwist_json_builder_destroy(jb);
 * @endcode
 *
 * Keys: inside an object every value needs a key; a NULL key there makes the
 * builder fail. Inside an array, and for the outermost value, the key is
 * ignored. An end call that does not match the open container, or nesting
 * deeper than 256, also makes it fail. A failed builder ignores later calls
 * and cwist_json_get_raw() returns NULL.
 */

typedef struct cwist_json_builder {
    cwist_sstring *buffer;
    bool needs_comma;
} cwist_json_builder;

/**
 * @brief Create a new JSON builder.
 */
cwist_json_builder *cwist_json_builder_create(void);

/**
 * @brief Destroy a JSON builder.
 */
void cwist_json_builder_destroy(cwist_json_builder *b);

/**
 * @brief Begin a JSON object.
 */
void cwist_json_begin_object(cwist_json_builder *b);

/**
 * @brief Begin a JSON object as the value of member @p key (inside an
 * object). A NULL key begins a bare object, like cwist_json_begin_object().
 */
void cwist_json_begin_object_key(cwist_json_builder *b, const char *key);

/**
 * @brief End a JSON object.
 */
void cwist_json_end_object(cwist_json_builder *b);

/**
 * @brief Begin a JSON array.
 */
void cwist_json_begin_array(cwist_json_builder *b, const char *key);

/**
 * @brief End a JSON array.
 */
void cwist_json_end_array(cwist_json_builder *b);

/**
 * @brief Add a string value.
 */
void cwist_json_add_string(cwist_json_builder *b, const char *key, const char *value);

/**
 * @brief Add an integer value.
 */
void cwist_json_add_int(cwist_json_builder *b, const char *key, int value);

/**
 * @brief Add a boolean value.
 */
void cwist_json_add_bool(cwist_json_builder *b, const char *key, bool value);

/**
 * @brief Add a null value.
 */
void cwist_json_add_null(cwist_json_builder *b, const char *key);

/**
 * @brief Add a signed 64-bit integer value.
 * @param b   Builder to update.
 * @param key Member name; required inside an object, ignored elsewhere.
 * @param val Signed 64-bit integer payload formatted in base 10.
 * @return CWIST_SUCCESS on success, or an error on invalid input/OOM.
 */
cwist_error_t cwist_json_add_int64(cwist_json_builder *b, const char *key, int64_t val);

/**
 * @brief Add an unsigned 64-bit integer value.
 * @param b   Builder to update.
 * @param key Member name; required inside an object, ignored elsewhere.
 * @param val Unsigned 64-bit integer payload formatted in base 10.
 * @return CWIST_SUCCESS on success, or an error on invalid input/OOM.
 */
cwist_error_t cwist_json_add_uint64(cwist_json_builder *b, const char *key, uint64_t val);

/**
 * @brief Add a finite IEEE-754 double value.
 *
 * Non-finite values (NaN, +Inf, -Inf) are rejected with
 * CWIST_ERROR_INVALID_PARAM without corrupting the builder state.
 *
 * @param b   Builder to update.
 * @param key Member name; required inside an object, ignored elsewhere.
 * @param val Finite double value to format.
 * @return CWIST_SUCCESS on success, or an error on invalid input/OOM.
 */
cwist_error_t cwist_json_add_double(cwist_json_builder *b, const char *key, double val);

/**
 * @brief Add a pre-serialized raw JSON value verbatim.
 *
 * NULL or blank @p raw_json is rejected with CWIST_ERROR_INVALID_PARAM
 * without corrupting the builder state.
 *
 * @param b        Builder to update.
 * @param key      Member name; required inside an object, ignored elsewhere.
 * @param raw_json Pre-serialized JSON value text (object, array, primitive).
 * @return CWIST_SUCCESS on success, or an error on invalid input/OOM.
 */
cwist_error_t cwist_json_add_raw(cwist_json_builder *b, const char *key, const char *raw_json);

/**
 * @brief Returns the raw string buffer. Invalidated on destroy.
 * Returns NULL if any call failed (an allocation failure, a missing key inside
 * an object, an end that does not match) and while a container is still
 * open, so text that is not JSON is never returned.
 */
const char *cwist_json_get_raw(cwist_json_builder *b);

#endif
