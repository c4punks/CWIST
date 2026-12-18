/** @file json_builder.h
 * @brief json_builder.h interface.
 */
#ifndef __CWIST_JSON_BUILDER_H__
#define __CWIST_JSON_BUILDER_H__

#include <cwist/sstring.h>
#include <stdbool.h>

/*
 * Simple JSON String Builder
 *
 * Usage:
 * cwist_json_builder *jb = cwist_json_builder_create();
 * cwist_json_begin_object(jb);
 * cwist_json_add_string(jb, "message", "Hello");
 * cwist_json_add_int(jb, "code", 200);
 * cwist_json_end_object(jb);
 * const char *json = cwist_json_get_raw(jb); // owned by jb; NULL on failure
 * cwist_json_builder_destroy(jb);             // json is invalid after this
 *
 * Inside an object every value needs a key; inside an array the key is
 * ignored. See cwist/core/utils/json_builder.h for the full rules.
 */

typedef struct cwist_json_builder {
    cwist_sstring *buffer;
    bool needs_comma;
} cwist_json_builder;

cwist_json_builder *cwist_json_builder_create(void);
void cwist_json_builder_destroy(cwist_json_builder *b);

void cwist_json_begin_object(cwist_json_builder *b);

/**
 * @brief Begin a JSON object as the value of member @p key (inside an
 * object). A NULL key begins a bare object, like cwist_json_begin_object().
 */
void cwist_json_begin_object_key(cwist_json_builder *b, const char *key);
void cwist_json_end_object(cwist_json_builder *b);
void cwist_json_begin_array(cwist_json_builder *b, const char *key);
void cwist_json_end_array(cwist_json_builder *b);

void cwist_json_add_string(cwist_json_builder *b, const char *key, const char *value);
void cwist_json_add_int(cwist_json_builder *b, const char *key, int value);
void cwist_json_add_bool(cwist_json_builder *b, const char *key, bool value);
void cwist_json_add_null(cwist_json_builder *b, const char *key);

/// Returns the raw string buffer. Invalidated on destroy.
const char *cwist_json_get_raw(cwist_json_builder *b);

#endif
