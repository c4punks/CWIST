#include <cwist/net/graphql/graphql.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/core/sstring/sstring.h>
#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#include <stdio.h>
#include "../../core/utils/number_internal.h"
#include "../../core/utils/json_internal.h"

#ifndef CWIST_GRAPHQL_MAX_TOTAL_FIELDS
#define CWIST_GRAPHQL_MAX_TOTAL_FIELDS 256U
#endif
#ifndef CWIST_GRAPHQL_MAX_ARGS
#define CWIST_GRAPHQL_MAX_ARGS 64U
#endif
#ifndef CWIST_GRAPHQL_MAX_REQUEST_SIZE
#define CWIST_GRAPHQL_MAX_REQUEST_SIZE (256U * 1024U)
#endif
#ifndef CWIST_GRAPHQL_MAX_VAR_DEPTH
#define CWIST_GRAPHQL_MAX_VAR_DEPTH 16U
#endif
#ifndef CWIST_GRAPHQL_MAX_VAR_NODES
#define CWIST_GRAPHQL_MAX_VAR_NODES 4096U
#endif
#ifndef CWIST_GRAPHQL_MAX_DUP_NODES
#define CWIST_GRAPHQL_MAX_DUP_NODES 8192U
#endif
#ifndef CWIST_GRAPHQL_MAX_VALUE_DEPTH
#define CWIST_GRAPHQL_MAX_VALUE_DEPTH 16U
#endif
#ifndef CWIST_GRAPHQL_MAX_VALUE_NODES
#define CWIST_GRAPHQL_MAX_VALUE_NODES 1024U
#endif
#ifndef CWIST_GRAPHQL_MAX_JSON_DUP_DEPTH
#define CWIST_GRAPHQL_MAX_JSON_DUP_DEPTH 32U
#endif
#ifndef CWIST_GRAPHQL_MAX_JSON_DUP_NODES
#define CWIST_GRAPHQL_MAX_JSON_DUP_NODES 16384U
#endif

static int gql_cmp_key(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static bool gql_has_dup_keys_walk(const cJSON *node, unsigned int depth, size_t *nodes) {
    if (!node) return false;
    if (depth > CWIST_GRAPHQL_MAX_JSON_DUP_DEPTH) return true;
    if (*nodes >= CWIST_GRAPHQL_MAX_JSON_DUP_NODES) return true;
    (*nodes)++;

    if (cJSON_IsObject(node)) {
        size_t count = 0;
        size_t remaining = CWIST_GRAPHQL_MAX_JSON_DUP_NODES - *nodes;
        for (const cJSON *child = node->child; child; child = child->next) {
            if (!child->string) return true;
            if (count >= remaining) return true;
            count++;
        }
        if (count > 1) {
            if (count <= 32) {
                for (const cJSON *a = node->child; a; a = a->next) {
                    for (const cJSON *b = a->next; b; b = b->next) {
                        if (strcmp(a->string, b->string) == 0) return true;
                    }
                }
            } else {
                const char **keys = (const char **)cwist_alloc_array(count, sizeof(*keys));
                if (!keys) return true; /* fail closed on OOM */
                size_t idx = 0;
                for (const cJSON *child = node->child; child; child = child->next) {
                    keys[idx++] = child->string;
                }
                qsort(keys, count, sizeof(*keys), gql_cmp_key);
                bool dup = false;
                for (size_t i = 1; i < count; i++) {
                    if (strcmp(keys[i - 1], keys[i]) == 0) {
                        dup = true;
                        break;
                    }
                }
                cwist_free(keys);
                if (dup) return true;
            }
        }
        for (const cJSON *child = node->child; child; child = child->next) {
            if (gql_has_dup_keys_walk(child, depth + 1, nodes)) return true;
        }
    } else if (cJSON_IsArray(node)) {
        for (const cJSON *child = node->child; child; child = child->next) {
            if (gql_has_dup_keys_walk(child, depth + 1, nodes)) return true;
        }
    }
    return false;
}

bool cwist_graphql_internal_has_duplicate_keys(const cJSON *node) {
    size_t nodes = 0;
    return gql_has_dup_keys_walk(node, 0, &nodes);
}

static bool gql_check_json_budget(const cJSON *node, unsigned int depth, size_t *count,
                                  size_t max_nodes) {
    if (!node) return true;
    if (depth > CWIST_GRAPHQL_MAX_VAR_DEPTH) return false;
    if (*count >= max_nodes) return false;
    (*count)++;
    for (const cJSON *child = node->child; child; child = child->next) {
        if (!gql_check_json_budget(child, depth + 1, count, max_nodes)) return false;
    }
    return true;
}

typedef enum { GQL_OP_QUERY, GQL_OP_MUTATION, GQL_OP_SUBSCRIPTION } gql_op_type_t;

typedef struct graphql_field {
    char *name;
    cwist_graphql_resolver_fn fn;
    void *ctx;
    struct graphql_field *next;
} graphql_field_t;

struct cwist_graphql_schema {
    graphql_field_t *queries;
    graphql_field_t *mutations;
};

/**
 * @brief Wrap an integer status code in a cwist_error_t tagged as CWIST_ERR_INT16.
 * @param code Integer status to encode (0 on success, negative on failure).
 * @return Error value carrying @p code in its err_i16 member.
 */
static cwist_error_t gql_error(int code) {
    return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = code};
}

/**
 * @brief Test whether a character is valid in a GraphQL name at a given position.
 * @param c Character to test.
 * @param first True when testing the leading character of a name (only '_' or a
 *              letter are allowed there).
 * @retval true The character is allowed at that position.
 * @retval false The character is not allowed.
 */
static bool gql_name_char(char c, bool first) {
    if (first) return (c == '_' || isalpha((unsigned char)c));
    return (c == '_' || isalnum((unsigned char)c));
}

/**
 * @brief Validate that a C string conforms to the GraphQL Name production.
 * @param s String to validate (may be NULL).
 * @retval true The string is a non-empty, fully valid GraphQL name.
 * @retval false The string is NULL, empty, or contains invalid characters.
 */
static bool gql_name_valid(const char *s) {
    if (!s || !gql_name_char(*s, true)) return false;
    for (++s; *s; ++s) {
        if (!gql_name_char(*s, false)) return false;
    }
    return true;
}

/**
 * @brief Append an error object {"message": ...} to a cJSON errors array.
 * @details Silently does nothing if the error object cannot be allocated.
 * @param errors cJSON array receiving the error entry.
 * @param message Human-readable error message text (borrowed, copied into the array).
 */
static void gql_add_error(cJSON *errors, const char *message) {
    cJSON *e = cJSON_CreateObject();
    if (e) {
        cJSON_AddStringToObject(e, "message", message);
        cJSON_AddItemToArray(errors, e);
    }
}

static char *gql_name_dup(const char *start, size_t len) {
    char *name = cwist_alloc(len + 1);
    if (!name) return NULL;
    memcpy(name, start, len);
    name[len] = '\0';
    return name;
}

static int gql_hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int gql_hex_quad(const char *p, unsigned long *out) {
    unsigned long value = 0;
    for (int i = 0; i < 4; i++) {
        int digit = gql_hex_digit(p[i]);
        if (digit < 0) return -1;
        value = value * 16 + (unsigned long)digit;
    }
    *out = value;
    return 0;
}

static void gql_utf8_append(char *out, size_t *pos, unsigned long cp) {
    if (cp <= 0x7f) {
        out[(*pos)++] = (char)cp;
    } else if (cp <= 0x7ff) {
        out[(*pos)++] = (char)(0xc0 | (cp >> 6));
        out[(*pos)++] = (char)(0x80 | (cp & 0x3f));
    } else if (cp <= 0xffff) {
        out[(*pos)++] = (char)(0xe0 | (cp >> 12));
        out[(*pos)++] = (char)(0x80 | ((cp >> 6) & 0x3f));
        out[(*pos)++] = (char)(0x80 | (cp & 0x3f));
    } else {
        out[(*pos)++] = (char)(0xf0 | (cp >> 18));
        out[(*pos)++] = (char)(0x80 | ((cp >> 12) & 0x3f));
        out[(*pos)++] = (char)(0x80 | ((cp >> 6) & 0x3f));
        out[(*pos)++] = (char)(0x80 | (cp & 0x3f));
    }
}

static char *gql_decode_string(const char *src, size_t len) {
    char *out = cwist_alloc(len + 1);
    if (!out) return NULL;
    size_t pos = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x20) {
            cwist_free(out);
            return NULL;
        }
        if (c != '\\') {
            out[pos++] = (char)c;
            continue;
        }
        if (++i >= len) {
            cwist_free(out);
            return NULL;
        }
        char escape = src[i];
        const char *simple = NULL;
        switch (escape) {
            case '"': simple = "\""; break;
            case '\\': simple = "\\"; break;
            case '/': simple = "/"; break;
            case 'b': simple = "\b"; break;
            case 'f': simple = "\f"; break;
            case 'n': simple = "\n"; break;
            case 'r': simple = "\r"; break;
            case 't': simple = "\t"; break;
            case 'u': {
                if (i + 4 >= len || gql_hex_quad(src + i + 1, &(unsigned long){0}) != 0) {
                    cwist_free(out);
                    return NULL;
                }
                unsigned long cp = 0;
                (void)gql_hex_quad(src + i + 1, &cp);
                i += 4;
                if (cp == 0) {
                    cwist_free(out);
                    return NULL;
                }
                if (cp >= 0xd800 && cp <= 0xdbff) {
                    unsigned long low = 0;
                    if (i + 6 >= len || src[i + 1] != '\\' || src[i + 2] != 'u' ||
                        gql_hex_quad(src + i + 3, &low) != 0 || low < 0xdc00 || low > 0xdfff) {
                        cwist_free(out);
                        return NULL;
                    }
                    cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                    i += 6;
                } else if (cp >= 0xdc00 && cp <= 0xdfff) {
                    cwist_free(out);
                    return NULL;
                }
                gql_utf8_append(out, &pos, cp);
                continue;
            }
            default: cwist_free(out); return NULL;
        }
        out[pos++] = *simple;
    }
    out[pos] = '\0';
    return out;
}

/**
 * @brief Allocate an empty GraphQL schema with no query or mutation fields.
 * @return Newly allocated schema on success, NULL on allocation failure.
 *         The caller owns the result and must free it with
 *         cwist_graphql_schema_destroy().
 */
cwist_graphql_schema_t *cwist_graphql_schema_create(void) {
    cwist_graphql_schema_t *schema = (cwist_graphql_schema_t *)cwist_alloc(sizeof(*schema));
    if (schema) {
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(schema);
        schema->queries = NULL;
        schema->mutations = NULL;
    }
    return schema;
}

/**
 * @brief Free a linked list of graphql_field_t nodes and their name strings.
 * @param f Head of the list (may be NULL).
 */
static void free_fields(graphql_field_t *f) {
    while (f) {
        graphql_field_t *n = f->next;
        if (f->name) cwist_free(f->name);
        cwist_free(f);
        f = n;
    }
}

/**
 * @brief Destroy a schema and all registered query/mutation fields.
 * @param schema Schema to free (may be NULL).
 */
void cwist_graphql_schema_destroy(cwist_graphql_schema_t *schema) {
    if (!schema) return;
    free_fields(schema->queries);
    free_fields(schema->mutations);
    cwist_free(schema);
}

/**
 * @brief Insert or update a resolver field in a schema field list.
 * @details If a field with the same name already exists, its resolver and
 *          context are replaced in place; otherwise a new node is prepended.
 *          Field names are validated as GraphQL names.
 * @param head Pointer to the list head pointer.
 * @param field GraphQL field name.
 * @param resolver Resolver callback invoked when the field is queried.
 * @param ctx Opaque pointer passed to the resolver.
 * @retval true The field was registered (or updated).
 * @retval false Invalid argument, invalid field name, or allocation failure.
 */
static bool add_field(graphql_field_t **head, const char *field, cwist_graphql_resolver_fn resolver,
                      void *ctx) {
    if (!head || !gql_name_valid(field) || !resolver) return false;
    for (graphql_field_t *f = *head; f; f = f->next) {
        if (strcmp(f->name, field) == 0) {
            f->fn = resolver;
            f->ctx = ctx;
            return true;
        }
    }
    graphql_field_t *f = (graphql_field_t *)cwist_alloc(sizeof(*f));
    if (!f) return false;
    f->name = cwist_strdup(field);
    if (!f->name) {
        cwist_free(f);
        return false;
    }
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(f);
        cwist_gc_scope_disown(f->name);
    }
    f->fn = resolver;
    f->ctx = ctx;
    f->next = *head;
    *head = f;
    return true;
}

/**
 * @brief Register a resolver for a GraphQL query field.
 * @param schema Schema to register the field on.
 * @param field Query field name (must be a valid GraphQL name).
 * @param resolver Resolver callback invoked when the field is queried.
 * @param ctx Opaque pointer passed to the resolver.
 * @retval true The field was registered (or its resolver updated).
 * @retval false NULL schema or invalid field/resolver.
 */
bool cwist_graphql_add_query(cwist_graphql_schema_t *schema, const char *field,
                             cwist_graphql_resolver_fn resolver, void *ctx) {
    if (!schema) return false;
    return add_field(&schema->queries, field, resolver, ctx);
}

/**
 * @brief Register a resolver for a GraphQL mutation field.
 * @param schema Schema to register the field on.
 * @param field Mutation field name (must be a valid GraphQL name).
 * @param resolver Resolver callback invoked when the field is mutated.
 * @param ctx Opaque pointer passed to the resolver.
 * @retval true The field was registered (or its resolver updated).
 * @retval false NULL schema or invalid field/resolver.
 */
bool cwist_graphql_add_mutation(cwist_graphql_schema_t *schema, const char *field,
                                cwist_graphql_resolver_fn resolver, void *ctx) {
    if (!schema) return false;
    return add_field(&schema->mutations, field, resolver, ctx);
}

/**
 * @brief Look up a field by name in a schema field list.
 * @param head Head of the field list.
 * @param name Field name to find.
 * @return Matching field node, or NULL if not present.
 */
static graphql_field_t *gql_lookup(graphql_field_t *head, const char *name) {
    for (graphql_field_t *f = head; f; f = f->next) {
        if (strcmp(f->name, name) == 0) return f;
    }
    return NULL;
}

/**
 * @brief Advance a parse cursor past whitespace, commas, and GraphQL '#' comments.
 * @param p Current cursor position in the query text.
 * @return Pointer to the first character that is not insignificant.
 */
static const char *skip_ws_comments(const char *p) {
    while (*p) {
        if (isspace((unsigned char)*p) || *p == ',') {
            p++;
        } else if (*p == '#') {
            while (*p && *p != '\n' && *p != '\r') p++;
        } else {
            break;
        }
    }
    return p;
}

/**
 * Length of an IntValue or FloatValue token at p (GraphQL October 2021,
 * section 2.9.1 and 2.9.2), or 0 when p does not start a valid number:
 * -?(0|[1-9][0-9]*)(.[0-9]+)?([eE][+-]?[0-9]+)?, not followed by a digit,
 * '.' or a name character.
 */
static size_t gql_number_token(const char *p) {
    const char *s = p;
    if (*s == '-') s++;
    if (*s == '0') {
        s++;
    } else if (*s >= '1' && *s <= '9') {
        while (isdigit((unsigned char)*s)) s++;
    } else {
        return 0;
    }
    if (*s == '.') {
        s++;
        if (!isdigit((unsigned char)*s)) return 0;
        while (isdigit((unsigned char)*s)) s++;
    }
    if (*s == 'e' || *s == 'E') {
        s++;
        if (*s == '+' || *s == '-') s++;
        if (!isdigit((unsigned char)*s)) return 0;
        while (isdigit((unsigned char)*s)) s++;
    }
    if (isdigit((unsigned char)*s) || *s == '.' || gql_name_char(*s, true)) return 0;
    return (size_t)(s - p);
}

/**
 * @brief Parse a single GraphQL value (string, variable, number, boolean, null,
 *        enum literal, list literal, or input object literal) bounded by
 *        recursion depth and node budget.
 */
static const char *parse_value(const char *p, const cJSON *variables, cJSON **out_val,
                               cJSON *errors, bool skip_var_copy, size_t *dup_budget,
                               unsigned int depth, size_t *val_nodes) {
    *out_val = NULL;
    if (depth > CWIST_GRAPHQL_MAX_VALUE_DEPTH) {
        gql_add_error(errors, "Argument value nesting depth exceeds maximum allowed");
        return p;
    }
    if (val_nodes && ++(*val_nodes) > CWIST_GRAPHQL_MAX_VALUE_NODES) {
        gql_add_error(errors, "Argument value complexity limit exceeded");
        return p;
    }

    p = skip_ws_comments(p);
    cJSON *val = NULL;

    if (*p == '"') {
        p++;
        const char *str_start = p;
        while (*p && *p != '"') {
            if (*p == '\\' && *(p + 1))
                p += 2;
            else
                p++;
        }
        if (*p != '"') {
            gql_add_error(errors, "Unterminated string in argument");
            return p;
        }
        char *decoded = gql_decode_string(str_start, (size_t)(p - str_start));
        if (decoded) {
            val = cJSON_CreateString(decoded);
            cwist_free(decoded);
        } else {
            gql_add_error(errors, "Invalid string escape sequence");
        }
        p++;
    } else if (*p == '$') {
        p++;
        const char *var_start = p;
        if (!gql_name_char(*p, true)) {
            gql_add_error(errors, "Invalid variable name");
            return p;
        }
        while (*p && gql_name_char(*p, false)) p++;
        char *var_name = gql_name_dup(var_start, (size_t)(p - var_start));
        if (!var_name) {
            gql_add_error(errors, "Internal memory error parsing variable name");
            return p;
        }
        if ((!skip_var_copy || dup_budget) && variables && cJSON_IsObject(variables)) {
            cJSON *v = cJSON_GetObjectItemCaseSensitive(variables, var_name);
            if (v) {
                if (dup_budget) {
                    size_t nodes = 0;
                    if (!gql_check_json_budget(v, 0, &nodes, *dup_budget)) {
                        *dup_budget = 0;
                        gql_add_error(errors,
                                      "Variable expansion exceeds maximum allowed complexity");
                        cwist_free(var_name);
                        return p;
                    }
                    *dup_budget -= nodes;
                }
                if (!skip_var_copy) val = cJSON_Duplicate(v, true);
            }
        }
        if (!val) val = cJSON_CreateNull();
        cwist_free(var_name);
    } else if (isdigit((unsigned char)*p) || *p == '-') {
        size_t num_len = gql_number_token(p);
        if (num_len == 0 || num_len > 64) {
            gql_add_error(errors, "Invalid number in argument");
            return p;
        }
        /* The IntValue/FloatValue grammar is the JSON number grammar, and
         * cJSON parses numbers independently of the C locale. */
        val = cJSON_ParseWithLength(p, num_len);
        if (!val || !cJSON_IsNumber(val) ||
            !cwist_number_double_is_finite(cJSON_GetNumberValue(val))) {
            cJSON_Delete(val);
            gql_add_error(errors, "Number in argument is out of range");
            return p;
        }
        p += num_len;
    } else if (*p == '[') {
        p++;
        cJSON *arr = cJSON_CreateArray();
        if (!arr) {
            gql_add_error(errors, "Internal memory error parsing list argument");
            return p;
        }
        bool closed = false;
        while (*p) {
            p = skip_ws_comments(p);
            if (*p == ']') {
                closed = true;
                p++;
                break;
            }
            if (*p == '\0') break;
            cJSON *elem = NULL;
            p = parse_value(p, variables, &elem, errors, skip_var_copy, dup_budget, depth + 1,
                            val_nodes);
            if (!elem) {
                cJSON_Delete(arr);
                return p;
            }
            if (!cJSON_AddItemToArray(arr, elem)) {
                gql_add_error(errors, "Internal memory error inserting list element");
                cJSON_Delete(elem);
                cJSON_Delete(arr);
                return p;
            }
        }
        if (!closed) {
            gql_add_error(errors, "Unterminated list in argument");
            cJSON_Delete(arr);
            return p;
        }
        val = arr;
    } else if (*p == '{') {
        p++;
        cJSON *obj = cJSON_CreateObject();
        if (!obj) {
            gql_add_error(errors, "Internal memory error parsing input object");
            return p;
        }
        bool closed = false;
        while (*p) {
            p = skip_ws_comments(p);
            if (*p == '}') {
                closed = true;
                p++;
                break;
            }
            if (*p == '\0') break;
            const char *key_start = p;
            if (!gql_name_char(*p, true)) {
                gql_add_error(errors, "Invalid input object field name");
                cJSON_Delete(obj);
                return p;
            }
            while (*p && gql_name_char(*p, false)) p++;
            char *key_name = gql_name_dup(key_start, (size_t)(p - key_start));
            if (!key_name) {
                gql_add_error(errors, "Internal memory error parsing input object field");
                cJSON_Delete(obj);
                return p;
            }
            p = skip_ws_comments(p);
            if (*p != ':') {
                gql_add_error(errors, "Expected ':' after input object field name");
                cwist_free(key_name);
                cJSON_Delete(obj);
                return p;
            }
            p++;
            cJSON *field_val = NULL;
            p = parse_value(p, variables, &field_val, errors, skip_var_copy, dup_budget, depth + 1,
                            val_nodes);
            if (!field_val) {
                cwist_free(key_name);
                cJSON_Delete(obj);
                return p;
            }
            if (cJSON_GetObjectItemCaseSensitive(obj, key_name)) {
                gql_add_error(errors, "Duplicate input object field");
                cJSON_Delete(field_val);
                cwist_free(key_name);
                cJSON_Delete(obj);
                return p;
            }
            if (!cJSON_AddItemToObject(obj, key_name, field_val)) {
                gql_add_error(errors, "Internal memory error inserting input object field");
                cJSON_Delete(field_val);
                cwist_free(key_name);
                cJSON_Delete(obj);
                return p;
            }
            cwist_free(key_name);
        }
        if (!closed) {
            gql_add_error(errors, "Unterminated input object in argument");
            cJSON_Delete(obj);
            return p;
        }
        val = obj;
    } else if (strncmp(p, "true", 4) == 0 && !gql_name_char(p[4], false)) {
        val = cJSON_CreateBool(true);
        p += 4;
    } else if (strncmp(p, "false", 5) == 0 && !gql_name_char(p[5], false)) {
        val = cJSON_CreateBool(false);
        p += 5;
    } else if (strncmp(p, "null", 4) == 0 && !gql_name_char(p[4], false)) {
        val = cJSON_CreateNull();
        p += 4;
    } else if (gql_name_char(*p, true)) {
        /* Enum literal: bare GraphQL Name identifier (not true/false/null). */
        const char *enum_start = p;
        while (*p && gql_name_char(*p, false)) p++;
        char *enum_name = gql_name_dup(enum_start, (size_t)(p - enum_start));
        if (!enum_name) {
            gql_add_error(errors, "Internal memory error parsing enum argument");
            return p;
        }
        val = cJSON_CreateString(enum_name);
        cwist_free(enum_name);
    } else {
        gql_add_error(errors, "Unsupported argument value format");
        return p;
    }

    *out_val = val;
    return p;
}

/**
 * @brief Parse GraphQL arguments: ( arg1: "val", arg2: 123, arg3: $varName )
 * @details Strings, numbers, booleans, null, enum literals, list literals,
 *          input object literals, and variable references are supported.
 *          Parse failures are appended to @p errors and leave *out_args as NULL.
 * @param p Cursor positioned at or before the '('.
 * @param variables Optional cJSON object supplying variable values.
 * @param out_args Receives a newly allocated cJSON object with parsed
 *                 arguments (NULL if the field has no argument list).
 * @param errors cJSON array receiving parse error entries.
 * @return Advanced cursor past the closing ')'.
 */
static const char *parse_arguments(const char *p, const cJSON *variables, cJSON **out_args,
                                   cJSON *errors, bool skip_var_copy, size_t *dup_budget) {
    *out_args = NULL;
    p = skip_ws_comments(p);
    if (*p != '(') return p;
    p++;

    cJSON *args = cJSON_CreateObject();
    if (!args) {
        gql_add_error(errors, "Internal memory error parsing arguments");
        return p;
    }

    size_t arg_count = 0;
    size_t val_nodes = 0;
    bool closed = false;
    while (*p) {
        p = skip_ws_comments(p);
        if (*p == ')') {
            closed = true;
            p++;
            break;
        }
        if (*p == '\0') break;
        if (++arg_count > CWIST_GRAPHQL_MAX_ARGS) {
            gql_add_error(errors, "Argument count limit exceeded");
            cJSON_Delete(args);
            return p;
        }

        const char *name_start = p;
        if (!gql_name_char(*p, true)) {
            gql_add_error(errors, "Invalid argument name");
            cJSON_Delete(args);
            return p;
        }
        while (*p && gql_name_char(*p, false)) p++;
        char *arg_name = gql_name_dup(name_start, (size_t)(p - name_start));
        if (!arg_name) {
            gql_add_error(errors, "Internal memory error parsing argument name");
            cJSON_Delete(args);
            return p;
        }

        p = skip_ws_comments(p);
        if (*p != ':') {
            gql_add_error(errors, "Expected ':' after argument name");
            cwist_free(arg_name);
            cJSON_Delete(args);
            return p;
        }
        p++;

        cJSON *val = NULL;
        p = parse_value(p, variables, &val, errors, skip_var_copy, dup_budget, 1, &val_nodes);
        if (!val) {
            cwist_free(arg_name);
            cJSON_Delete(args);
            return p;
        }
        if (cJSON_GetObjectItemCaseSensitive(args, arg_name)) {
            gql_add_error(errors, "Duplicate argument name");
            cJSON_Delete(val);
            cwist_free(arg_name);
            cJSON_Delete(args);
            return p;
        }
        if (!cJSON_AddItemToObject(args, arg_name, val)) {
            gql_add_error(errors, "Internal memory error inserting argument");
            cJSON_Delete(val);
            cwist_free(arg_name);
            cJSON_Delete(args);
            return p;
        }
        cwist_free(arg_name);
    }

    if (!closed) {
        gql_add_error(errors, "Unterminated argument list");
        cJSON_Delete(args);
        return p;
    }
    *out_args = args;
    return p;
}

/**
 * @brief Parse optional field directives (`@include(if: ...)` and `@skip(if: ...)`).
 */
static const char *parse_directives(const char *p, const cJSON *variables, bool *out_included,
                                    cJSON *errors) {
    bool included = true;
    for (;;) {
        p = skip_ws_comments(p);
        if (*p != '@') break;
        p++;
        const char *name_start = p;
        if (!gql_name_char(*p, true)) {
            gql_add_error(errors, "Invalid directive name");
            break;
        }
        while (*p && gql_name_char(*p, false)) p++;
        size_t name_len = (size_t)(p - name_start);
        bool is_include = (name_len == 7 && memcmp(name_start, "include", 7) == 0);
        bool is_skip = (name_len == 4 && memcmp(name_start, "skip", 4) == 0);
        if (!is_include && !is_skip) {
            gql_add_error(errors, "Unsupported directive");
            break;
        }
        cJSON *dir_args = NULL;
        size_t dir_budget = 16;
        p = parse_arguments(p, variables, &dir_args, errors, false, &dir_budget);
        if (!dir_args) {
            if (cJSON_GetArraySize(errors) == 0)
                gql_add_error(errors, "Directive requires an 'if' argument");
            break;
        }
        cJSON *if_arg = cJSON_GetObjectItemCaseSensitive(dir_args, "if");
        if (cJSON_GetArraySize(dir_args) != 1 || !if_arg || !cJSON_IsBool(if_arg)) {
            gql_add_error(errors, "Directive requires a boolean 'if' argument");
            cJSON_Delete(dir_args);
            break;
        }
        bool cond = cJSON_IsTrue(if_arg);
        cJSON_Delete(dir_args);
        if (is_include)
            included = included && cond;
        else
            included = included && !cond;
    }
    if (out_included) *out_included = included;
    return p;
}

/** Advance past a selection set without treating strings or comments as structure. */
static const char *skip_selection_set(const char *p) {
    unsigned int depth = 0;
    bool in_string = false;
    bool escaped = false;
    while (*p) {
        if (in_string) {
            if (escaped)
                escaped = false;
            else if (*p == '\\')
                escaped = true;
            else if (*p == '"')
                in_string = false;
        } else if (*p == '#') {
            while (*p && *p != '\n' && *p != '\r') p++;
            continue;
        } else if (*p == '"') {
            in_string = true;
        } else if (*p == '{') {
            depth++;
        } else if (*p == '}' && --depth == 0) {
            return p + 1;
        }
        p++;
    }
    return p;
}

/** Find the operation selection set without entering variable default objects. */
static const char *skip_operation_prelude(const char *p) {
    unsigned int parens = 0;
    bool in_string = false;
    bool escaped = false;
    while (*p) {
        if (in_string) {
            if (escaped)
                escaped = false;
            else if (*p == '\\')
                escaped = true;
            else if (*p == '"')
                in_string = false;
        } else if (*p == '#') {
            while (*p && *p != '\n' && *p != '\r') p++;
            continue;
        } else if (*p == '"') {
            in_string = true;
        } else if (*p == '(') {
            parens++;
        } else if (*p == ')' && parens > 0) {
            parens--;
        } else if (*p == '{' && parens == 0) {
            return p;
        }
        p++;
    }
    return p;
}

static bool gql_add_or_merge(cJSON *parent, const char *key, cJSON *value, unsigned int depth) {
    if (depth > CWIST_GRAPHQL_MAX_DEPTH) {
        cJSON_Delete(value);
        return false;
    }
    cJSON *existing = cJSON_GetObjectItemCaseSensitive(parent, key);
    if (!existing) {
        if (cJSON_AddItemToObject(parent, key, value)) return true;
        cJSON_Delete(value);
        return false;
    }
    if (cJSON_IsObject(existing) && cJSON_IsObject(value)) {
        cJSON *child = value->child;
        while (child) {
            cJSON *next = child->next;
            cJSON_DetachItemViaPointer(value, child);
            if (!gql_add_or_merge(existing, child->string, child, depth + 1)) {
                cJSON_Delete(value);
                return false;
            }
            child = next;
        }
        cJSON_Delete(value);
        return true;
    }
    if (!value->string || strcmp(value->string, key) != 0) {
        size_t key_len = strlen(key) + 1;
        char *key_copy = (char *)cJSON_malloc(key_len);
        if (!key_copy) {
            cJSON_Delete(value);
            return false;
        }
        memcpy(key_copy, key, key_len);
        if (!(value->type & cJSON_StringIsConst) && value->string) cJSON_free(value->string);
        value->string = key_copy;
        value->type &= ~cJSON_StringIsConst;
    }
    if (cJSON_ReplaceItemViaPointer(parent, existing, value)) return true;
    cJSON_Delete(value);
    return false;
}

static cJSON *gql_dup_with_budget(const cJSON *src, size_t *dup_budget, cJSON *errors) {
    if (!src) return cJSON_CreateNull();
    if (dup_budget) {
        size_t nodes = 0;
        if (!gql_check_json_budget(src, 0, &nodes, *dup_budget)) {
            *dup_budget = 0;
            gql_add_error(errors, "Response expansion exceeds maximum allowed complexity");
            return cJSON_CreateNull();
        }
        *dup_budget -= nodes;
    }
    cJSON *dup = cJSON_Duplicate(src, true);
    return dup ? dup : cJSON_CreateNull();
}

/**
 * Parse and execute field selections recursively. parent_value is the object
 * returned by the parent resolver, or NULL at the operation root.
 */
static const char *parse_selection_set(const char *p, graphql_field_t *schema_fields,
                                       gql_op_type_t op_type, const cJSON *variables,
                                       cJSON *parent_data, cJSON *errors, const cJSON *parent_value,
                                       unsigned int depth, size_t *total_fields, size_t *dup_budget,
                                       bool validate_only) {
    if (depth > CWIST_GRAPHQL_MAX_DEPTH) {
        gql_add_error(errors, "Query selection depth exceeds maximum allowed");
        return p;
    }

    p = skip_ws_comments(p);
    if (*p != '{') return p;
    p++;

    size_t field_count = 0;
    bool closed = false;
    while (*p) {
        p = skip_ws_comments(p);
        if (*p == '}') {
            closed = true;
            p++;
            break;
        }
        if (*p == '\0') break;
        if (++field_count > CWIST_GRAPHQL_MAX_FIELDS) {
            gql_add_error(errors, "Field count limit exceeded");
            break;
        }
        if (total_fields && ++(*total_fields) > CWIST_GRAPHQL_MAX_TOTAL_FIELDS) {
            gql_add_error(errors, "Total field count limit exceeded");
            break;
        }

        const char *name_start = p;
        if (!gql_name_char(*p, true)) {
            gql_add_error(errors, "Invalid field name syntax");
            break;
        }
        while (*p && gql_name_char(*p, false)) p++;
        size_t name_len = (size_t)(p - name_start);
        char *token1 = gql_name_dup(name_start, name_len);
        char *field_name = token1 ? gql_name_dup(name_start, name_len) : NULL;
        char *output_key = token1 ? gql_name_dup(name_start, name_len) : NULL;
        if (!token1 || !field_name || !output_key) {
            gql_add_error(errors, "Internal memory error parsing field name");
            cwist_free(token1);
            cwist_free(field_name);
            cwist_free(output_key);
            break;
        }

        p = skip_ws_comments(p);
        if (*p == ':') {
            p++;
            p = skip_ws_comments(p);
            const char *field_start = p;
            if (!gql_name_char(*p, true)) {
                gql_add_error(errors, "Invalid field name after alias");
                cwist_free(token1);
                cwist_free(field_name);
                cwist_free(output_key);
                break;
            }
            while (*p && gql_name_char(*p, false)) p++;
            char *alias_name = gql_name_dup(field_start, (size_t)(p - field_start));
            if (!alias_name) {
                gql_add_error(errors, "Internal memory error parsing aliased field");
                cwist_free(token1);
                cwist_free(field_name);
                cwist_free(output_key);
                break;
            }
            cwist_free(field_name);
            field_name = alias_name;
        }

        cJSON *args = NULL;
        p = parse_arguments(p, variables, &args, errors, validate_only, dup_budget);

        bool included = true;
        p = parse_directives(p, variables, &included, errors);

        p = skip_ws_comments(p);
        bool has_subsel = (*p == '{');

        if (!validate_only && !included) {
            if (args) cJSON_Delete(args);
            if (has_subsel) p = skip_selection_set(p);
            cwist_free(token1);
            cwist_free(field_name);
            cwist_free(output_key);
            continue;
        }

        cJSON *val = NULL;
        const cJSON *source_val = NULL;
        bool is_typename = (strcmp(field_name, "__typename") == 0);
        /* Root resolvers answer only at the operation root. Below it a field
         * is read from the object its parent returned (#954). */
        graphql_field_t *f = parent_value ? NULL : gql_lookup(schema_fields, field_name);
        cJSON *parent_item =
            parent_value ? cJSON_GetObjectItemCaseSensitive(parent_value, field_name) : NULL;
        if (validate_only) {
            if (is_typename) {
                val = cJSON_CreateString(
                    parent_value ? "Object" : (op_type == GQL_OP_MUTATION ? "Mutation" : "Query"));
                source_val = val;
            } else {
                if (!f && !parent_value) {
                    size_t err_len = strlen(field_name) + 32;
                    char *err_buf = cwist_alloc(err_len);
                    if (err_buf) {
                        snprintf(err_buf, err_len, "Cannot query field '%s' on schema", field_name);
                        gql_add_error(errors, err_buf);
                        cwist_free(err_buf);
                    }
                }
                val = cJSON_CreateObject();
                source_val = val;
            }
        } else if (is_typename && !f) {
            if (!parent_value) {
                val = cJSON_CreateString(op_type == GQL_OP_MUTATION ? "Mutation" : "Query");
            } else if (parent_item && cJSON_IsString(parent_item) && parent_item->valuestring) {
                val = gql_dup_with_budget(parent_item, dup_budget, errors);
            } else {
                val = cJSON_CreateString("Object");
            }
            source_val = val;
        } else if (!f && parent_item) {
            if (has_subsel && (cJSON_IsObject(parent_item) || cJSON_IsArray(parent_item))) {
                /* Borrow parent_item directly for sub-selection so unselected
                 * sibling fields are neither copied nor charged to dup_budget. */
                source_val = parent_item;
            } else {
                val = gql_dup_with_budget(parent_item, dup_budget, errors);
                source_val = val;
            }
        } else if (!f) {
            size_t err_len = strlen(field_name) + 32;
            char *err_buf = cwist_alloc(err_len);
            if (err_buf) {
                snprintf(err_buf, err_len, "Cannot query field '%s' on schema", field_name);
                gql_add_error(errors, err_buf);
                cwist_free(err_buf);
            }
            val = cJSON_CreateNull();
            source_val = val;
        } else {
            val = f->fn(args, variables, f->ctx);
            if (!val) val = cJSON_CreateNull();
            source_val = val;
        }
        if (args) cJSON_Delete(args);

        if (has_subsel) {
            /* The response holds only the selected fields, built from the
             * resolved value; unselected members are never copied (#953). */
            if (cJSON_IsObject(source_val)) {
                bool budget_ok = true;
                if (!validate_only && dup_budget) {
                    if (*dup_budget == 0) {
                        gql_add_error(errors,
                                      "Response expansion exceeds maximum allowed complexity");
                        budget_ok = false;
                    } else {
                        (*dup_budget)--;
                    }
                }
                cJSON *selected = budget_ok ? cJSON_CreateObject() : NULL;
                if (selected) {
                    p = parse_selection_set(p, schema_fields, op_type, variables, selected, errors,
                                            source_val, depth + 1, total_fields,
                                            included ? dup_budget : NULL, validate_only);
                } else {
                    if (budget_ok)
                        gql_add_error(errors, "Internal memory error building selection");
                    p = skip_selection_set(p);
                }
                cJSON_Delete(val);
                val = selected ? selected : cJSON_CreateNull();
            } else if (cJSON_IsArray(source_val)) {
                cJSON *list = cJSON_CreateArray();
                const char *sel = p;
                const char *end = skip_selection_set(p);
                size_t base_total = total_fields ? *total_fields : 0;
                size_t max_after = base_total;
                const cJSON *item = NULL;
                cJSON_ArrayForEach(item, source_val) {
                    if (!list) break;
                    if (!validate_only && dup_budget) {
                        if (*dup_budget == 0) {
                            gql_add_error(errors,
                                          "Response expansion exceeds maximum allowed complexity");
                            break;
                        }
                        (*dup_budget)--;
                    }
                    cJSON *entry = NULL;
                    if (cJSON_IsObject(item)) {
                        entry = cJSON_CreateObject();
                        if (entry) {
                            size_t elem_total = base_total;
                            (void)parse_selection_set(sel, schema_fields, op_type, variables, entry,
                                                      errors, item, depth + 1,
                                                      total_fields ? &elem_total : NULL, dup_budget,
                                                      validate_only);
                            if (elem_total > max_after) max_after = elem_total;
                        }
                    } else if (cJSON_IsNull(item)) {
                        entry = cJSON_CreateNull();
                    } else {
                        gql_add_error(errors, "Selection set cannot be applied to a scalar value");
                        entry = cJSON_CreateNull();
                    }
                    if (!entry || !cJSON_AddItemToArray(list, entry)) {
                        cJSON_Delete(entry);
                        cJSON_Delete(list);
                        list = NULL;
                    }
                    if (!validate_only && dup_budget && *dup_budget == 0) break;
                }
                if (total_fields) *total_fields = max_after;
                if (!list) gql_add_error(errors, "Internal memory error building selection");
                p = end;
                cJSON_Delete(val);
                val = list ? list : cJSON_CreateNull();
            } else if (cJSON_IsNull(source_val)) {
                p = skip_selection_set(p);
            } else {
                gql_add_error(errors, "Selection set cannot be applied to a scalar value");
                p = skip_selection_set(p);
            }
        }

        if (val && !gql_add_or_merge(parent_data, output_key, val, 0))
            gql_add_error(errors, "Internal memory error merging selection");
        cwist_free(token1);
        cwist_free(field_name);
        cwist_free(output_key);
    }

    if (!closed) gql_add_error(errors, "Unterminated selection set");
    return p;
}

typedef struct {
    const char *selection;
    const char *end;
    gql_op_type_t type;
} gql_operation_selection;

static bool gql_select_operation(const char *document, const char *name,
                                 gql_operation_selection *selected, const char **error) {
    size_t count = 0, matches = 0;
    bool has_anonymous = false;
    const char *p = skip_ws_comments(document);
    while (*p) {
        gql_op_type_t type = GQL_OP_QUERY;
        const char *candidate = NULL;
        size_t candidate_len = 0;
        const char *selection = NULL;
        if (*p == '{') {
            selection = p;
            has_anonymous = true;
        } else {
            if (strncmp(p, "mutation", 8) == 0 && !gql_name_char(p[8], false)) {
                type = GQL_OP_MUTATION;
                p += 8;
            } else if (strncmp(p, "query", 5) == 0 && !gql_name_char(p[5], false)) {
                p += 5;
            } else if (strncmp(p, "subscription", 12) == 0 && !gql_name_char(p[12], false)) {
                type = GQL_OP_SUBSCRIPTION;
                p += 12;
            } else {
                *error = count ? "Unexpected trailing content after operation"
                               : "Expected query or mutation operation";
                return false;
            }
            p = skip_ws_comments(p);
            if (gql_name_char(*p, true)) {
                candidate = p;
                do {
                    p++;
                } while (gql_name_char(*p, false));
                candidate_len = (size_t)(p - candidate);
                p = skip_ws_comments(p);
            } else {
                has_anonymous = true;
            }
            selection = skip_operation_prelude(p);
        }
        if (!selection || *selection != '{') {
            *error = "Expected '{' to begin selection set";
            return false;
        }
        const char *end = skip_selection_set(selection);
        count++;
        if ((!name && count == 1) || (name && candidate && strlen(name) == candidate_len &&
                                      strncmp(name, candidate, candidate_len) == 0)) {
            selected->selection = selection;
            selected->end = end;
            selected->type = type;
            matches++;
        }
        p = skip_ws_comments(end);
    }
    if (count == 0) {
        *error = "Expected query or mutation operation";
        return false;
    }
    if (count > 1 && has_anonymous) {
        *error = "Anonymous operation must be the only operation";
        return false;
    }
    if (name && matches != 1) {
        *error = "Unknown or duplicate operationName";
        return false;
    }
    if (!name && count != 1) {
        *error = "operationName is required for documents with multiple operations";
        return false;
    }
    return true;
}

/**
 * @brief Execute a GraphQL query or mutation from a JSON request body.
 * @details The request must be a JSON object with a string "query" member and
 *          an optional "variables" object. On success *out_json receives a
 *          compact JSON response of the form {"data": {...}} with an "errors"
 *          array added when resolution produced errors. Ownership of
 *          *out_json transfers to the caller.
 * @param schema Schema providing the query/mutation fields.
 * @param request_json JSON-encoded GraphQL request text.
 * @param out_json Receives the response body string on success.
 * @return 0 on success, non-zero on invalid arguments or internal failure.
 */
cwist_error_t cwist_graphql_execute(cwist_graphql_schema_t *schema, const char *request_json,
                                    cwist_sstring **out_json) {
    if (!schema || !request_json || !out_json) return gql_error(-1);
    *out_json = NULL;
    if (strnlen(request_json, CWIST_GRAPHQL_MAX_REQUEST_SIZE + 1) > CWIST_GRAPHQL_MAX_REQUEST_SIZE)
        return gql_error(-1);
    if (cwist_json_has_nul_escape(request_json)) return gql_error(-1);

    cJSON *request = cJSON_ParseWithOpts(request_json, NULL, true);
    if (!request || cwist_graphql_internal_has_duplicate_keys(request)) {
        cJSON_Delete(request);
        return gql_error(-1);
    }
    cJSON *root = cJSON_CreateObject();
    cJSON *data = cJSON_CreateObject();
    cJSON *errors = cJSON_CreateArray();

    if (!root || !data || !errors) {
        cJSON_Delete(request);
        cJSON_Delete(root);
        cJSON_Delete(data);
        cJSON_Delete(errors);
        return gql_error(-1);
    }
    if (!cJSON_AddItemToObject(root, "data", data)) {
        cJSON_Delete(request);
        cJSON_Delete(root);
        cJSON_Delete(data);
        cJSON_Delete(errors);
        return gql_error(-1);
    }
    if (!cJSON_AddItemToObject(root, "errors", errors)) {
        cJSON_Delete(request);
        cJSON_Delete(root);
        cJSON_Delete(errors);
        return gql_error(-1);
    }

    cJSON *query = cJSON_GetObjectItemCaseSensitive(request, "query");
    cJSON *variables = cJSON_GetObjectItemCaseSensitive(request, "variables");
    cJSON *operation_name_json = cJSON_GetObjectItemCaseSensitive(request, "operationName");
    size_t var_nodes = 0;

    if (variables && !cJSON_IsObject(variables) && !cJSON_IsNull(variables)) {
        gql_add_error(errors, "GraphQL variables must be an object");
    } else if (cJSON_IsObject(variables) &&
               !gql_check_json_budget(variables, 0, &var_nodes, CWIST_GRAPHQL_MAX_VAR_NODES)) {
        gql_add_error(errors, "GraphQL variables exceed maximum allowed depth or size");
    } else if (operation_name_json && !cJSON_IsString(operation_name_json) &&
               !cJSON_IsNull(operation_name_json)) {
        gql_add_error(errors, "GraphQL operationName must be a string");
    } else if (!cJSON_IsString(query) || !query->valuestring) {
        gql_add_error(errors, "GraphQL request must contain a string 'query'");
    } else if (strlen(query->valuestring) > CWIST_GRAPHQL_MAX_QUERY_SIZE) {
        gql_add_error(errors, "Query string exceeds maximum allowed size");
    } else {
        const char *operation_name =
            cJSON_IsString(operation_name_json) ? operation_name_json->valuestring : NULL;
        gql_operation_selection selected = {0};
        const char *selection_error = NULL;
        if (!gql_select_operation(query->valuestring, operation_name, &selected,
                                  &selection_error)) {
            gql_add_error(errors, selection_error);
        } else if (selected.type == GQL_OP_SUBSCRIPTION) {
            gql_add_error(errors, "Expected query or mutation operation");
        } else {
            graphql_field_t *target_schema =
                (selected.type == GQL_OP_MUTATION) ? schema->mutations : schema->queries;
            cJSON *validated = cJSON_CreateObject();
            if (!validated) {
                gql_add_error(errors, "Internal memory error validating query");
            } else {
                size_t dup_budget = CWIST_GRAPHQL_MAX_DUP_NODES;
                size_t total_fields = 0;
                const char *end = parse_selection_set(selected.selection, target_schema,
                                                      selected.type, variables, validated, errors,
                                                      NULL, 1, &total_fields, &dup_budget, true);
                /* selected.end is the byte after the closing brace; what may
                 * follow it (ignored tokens, another operation) was already
                 * checked by gql_select_operation(). */
                if (end != selected.end)
                    gql_add_error(errors, "Unexpected trailing content after operation");
                if (cJSON_GetArraySize(errors) == 0) {
                    dup_budget = CWIST_GRAPHQL_MAX_DUP_NODES;
                    total_fields = 0;
                    (void)parse_selection_set(selected.selection, target_schema, selected.type,
                                              variables, data, errors, NULL, 1, &total_fields,
                                              &dup_budget, false);
                }
                cJSON_Delete(validated);
            }
        }
    }

    if (cJSON_GetArraySize(errors) == 0) {
        cJSON_DeleteItemFromObjectCaseSensitive(root, "errors");
    }

    char *printed = cJSON_PrintUnformatted(root);
    cJSON_Delete(request);
    cJSON_Delete(root);

    if (!printed) return gql_error(-1);

    *out_json = cwist_sstring_create();
    if (!*out_json) {
        cJSON_free(printed);
        return gql_error(-1);
    }
    cwist_error_t out_err = cwist_sstring_assign(*out_json, printed);
    cJSON_free(printed);
    if (!cwist_error_is_ok(&out_err)) {
        cwist_error_dispose(&out_err);
        cwist_sstring_destroy(*out_json);
        *out_json = NULL;
        return gql_error(-1);
    }
    cwist_error_dispose(&out_err);

    return gql_error(0);
}

static const char *validate_sub_selection_set(const char *p, const cJSON *variables,
                                              unsigned int depth, size_t *total_fields,
                                              cJSON *errors) {
    if (depth > CWIST_GRAPHQL_MAX_DEPTH) {
        gql_add_error(errors, "Query selection depth exceeds maximum allowed");
        return NULL;
    }
    p = skip_ws_comments(p);
    if (*p != '{') return NULL;
    p++;

    size_t field_count = 0;
    while (*p) {
        p = skip_ws_comments(p);
        if (*p == '}') {
            if (field_count == 0) {
                gql_add_error(errors, "Empty selection set");
                return NULL;
            }
            return p + 1;
        }
        if (++field_count > CWIST_GRAPHQL_MAX_FIELDS) {
            gql_add_error(errors, "Field count limit exceeded");
            return NULL;
        }
        if (++(*total_fields) > CWIST_GRAPHQL_MAX_TOTAL_FIELDS) {
            gql_add_error(errors, "Total field count limit exceeded");
            return NULL;
        }
        if (!gql_name_char(*p, true)) {
            gql_add_error(errors, "Invalid field name syntax");
            return NULL;
        }
        while (*p && gql_name_char(*p, false)) p++;
        p = skip_ws_comments(p);
        if (*p == ':') {
            p++;
            p = skip_ws_comments(p);
            if (!gql_name_char(*p, true)) {
                gql_add_error(errors, "Invalid field name after alias");
                return NULL;
            }
            while (*p && gql_name_char(*p, false)) p++;
        }
        cJSON *sub_args = NULL;
        p = parse_arguments(p, variables, &sub_args, errors, true, NULL);
        cJSON_Delete(sub_args);
        if (cJSON_GetArraySize(errors) != 0) return NULL;
        p = parse_directives(p, variables, NULL, errors);
        if (cJSON_GetArraySize(errors) != 0) return NULL;
        p = skip_ws_comments(p);
        if (*p == '{') {
            p = validate_sub_selection_set(p, variables, depth + 1, total_fields, errors);
            if (!p) return NULL;
        }
    }
    gql_add_error(errors, "Unterminated selection set");
    return NULL;
}

/**
 * @brief Internal subscription parser preserving root alias and nested
 *        selection set slice for graphql_ws.c (#1869).
 */
bool cwist_graphql_internal_parse_subscription(const char *query, const char *operation_name,
                                               const cJSON *variables, char *field_out,
                                               size_t field_cap, char *alias_out, size_t alias_cap,
                                               cJSON **args_out, char **selection_out) {
    if (selection_out) *selection_out = NULL;
    if (alias_out && alias_cap > 0) alias_out[0] = '\0';
    if (!query || !field_out || field_cap == 0 || !args_out) return false;
    *args_out = NULL;
    field_out[0] = '\0';

    if (cJSON_IsObject(variables)) {
        size_t var_nodes = 0;
        if (!gql_check_json_budget(variables, 0, &var_nodes, CWIST_GRAPHQL_MAX_VAR_NODES))
            return false;
    }

    gql_operation_selection selected = {0};
    const char *selection_error = NULL;
    if (!gql_select_operation(query, operation_name, &selected, &selection_error) ||
        selected.type != GQL_OP_SUBSCRIPTION || !selected.selection || *selected.selection != '{') {
        return false;
    }

    const char *p = selected.selection + 1;
    p = skip_ws_comments(p);
    if (*p == '}' || !gql_name_char(*p, true)) return false;

    const char *name_start = p;
    while (*p && gql_name_char(*p, false)) p++;
    size_t name_len = (size_t)(p - name_start);
    char *token = gql_name_dup(name_start, name_len);
    char *output_key = token ? gql_name_dup(name_start, name_len) : NULL;
    if (!token || !output_key) {
        cwist_free(token);
        cwist_free(output_key);
        return false;
    }

    p = skip_ws_comments(p);
    if (*p == ':') {
        p++;
        p = skip_ws_comments(p);
        name_start = p;
        if (!gql_name_char(*p, true)) {
            cwist_free(token);
            cwist_free(output_key);
            return false;
        }
        while (*p && gql_name_char(*p, false)) p++;
        char *real_field = gql_name_dup(name_start, (size_t)(p - name_start));
        if (!real_field) {
            cwist_free(token);
            cwist_free(output_key);
            return false;
        }
        cwist_free(token);
        token = real_field;
    }

    size_t out_len = strlen(token);
    size_t key_len = strlen(output_key);
    if (out_len >= field_cap || (alias_out && key_len >= alias_cap)) {
        cwist_free(token);
        cwist_free(output_key);
        return false;
    }
    memcpy(field_out, token, out_len + 1);
    if (alias_out && alias_cap > 0) memcpy(alias_out, output_key, key_len + 1);
    cwist_free(token);
    cwist_free(output_key);

    cJSON *errors = cJSON_CreateArray();
    if (!errors) return false;
    size_t dup_budget = CWIST_GRAPHQL_MAX_DUP_NODES;
    const char *end = parse_arguments(p, variables, args_out, errors, false, &dup_budget);
    const char *sel_start = NULL;
    const char *sel_end = NULL;
    end = skip_ws_comments(end);
    if (*end == '{') {
        sel_start = end;
        size_t total_fields = 1;
        end = validate_sub_selection_set(end, variables, 2, &total_fields, errors);
        sel_end = end;
    }
    bool valid = end != NULL && cJSON_GetArraySize(errors) == 0;
    if (valid) {
        end = skip_ws_comments(end);
        valid = (*end == '}' && (end + 1) == selected.end);
    }
    cJSON_Delete(errors);
    if (!valid) {
        cJSON_Delete(*args_out);
        *args_out = NULL;
        return false;
    }
    if (selection_out && sel_start && sel_end && sel_end > sel_start) {
        size_t sel_len = (size_t)(sel_end - sel_start);
        char *sel_copy = cwist_alloc(sel_len + 1);
        if (!sel_copy) {
            cJSON_Delete(*args_out);
            *args_out = NULL;
            return false;
        }
        memcpy(sel_copy, sel_start, sel_len);
        sel_copy[sel_len] = '\0';
        *selection_out = sel_copy;
    }
    /* *args_out stays NULL when the field carries no arguments. */
    return true;
}

/**
 * @brief Filter a published subscription event payload through a validated
 *        nested selection set slice (#1869).
 */
cJSON *cwist_graphql_internal_apply_selection(const char *selection, const cJSON *variables,
                                              const cJSON *payload) {
    if (!selection || selection[0] == '\0')
        return payload ? cJSON_Duplicate(payload, true) : cJSON_CreateNull();
    if (!payload || cJSON_IsNull(payload)) return cJSON_CreateNull();

    cJSON *errors = cJSON_CreateArray();
    if (!errors) return NULL;
    size_t dup_budget = CWIST_GRAPHQL_MAX_DUP_NODES;
    cJSON *out = NULL;

    if (cJSON_IsObject(payload)) {
        out = cJSON_CreateObject();
        if (out) {
            size_t total_fields = 1;
            (void)parse_selection_set(selection, NULL, GQL_OP_QUERY, variables, out, errors,
                                      payload, 2, &total_fields, &dup_budget, false);
        }
    } else if (cJSON_IsArray(payload)) {
        out = cJSON_CreateArray();
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, payload) {
            if (!out) break;
            if (dup_budget == 0) break;
            dup_budget--;
            cJSON *entry = NULL;
            if (cJSON_IsObject(item)) {
                entry = cJSON_CreateObject();
                if (entry) {
                    size_t elem_fields = 1;
                    (void)parse_selection_set(selection, NULL, GQL_OP_QUERY, variables, entry,
                                              errors, item, 2, &elem_fields, &dup_budget, false);
                }
            } else {
                entry = cJSON_CreateNull();
            }
            if (!entry || !cJSON_AddItemToArray(out, entry)) {
                cJSON_Delete(entry);
                cJSON_Delete(out);
                out = NULL;
            }
        }
    } else {
        out = cJSON_CreateNull();
    }

    cJSON_Delete(errors);
    return out;
}

/**
 * @brief Extract the root field name and parsed arguments of a `subscription`
 *        operation.
 * @details Used by the experimental WS subscription layer
 *          (cwist/net/graphql/graphql_ws.h); not part of the query/mutation
 *          execute path. Only the first root field is reported, matching the
 *          single-stream model of the graphql-ws broker.
 * @param query GraphQL subscription query text.
 * @param variables Optional cJSON object of variable values.
 * @param field_out Buffer receiving the resolved root field name.
 * @param field_cap Capacity of @p field_out in bytes.
 * @param args_out Receives a newly allocated cJSON argument object (NULL when
 *                 the field carries no arguments); caller owns it.
 * @retval true The subscription field and arguments were extracted.
 * @retval false Invalid arguments or malformed subscription query.
 */
bool cwist_graphql_parse_subscription(const char *query, const cJSON *variables, char *field_out,
                                      size_t field_cap, cJSON **args_out) {
    return cwist_graphql_internal_parse_subscription(query, NULL, variables, field_out, field_cap,
                                                     NULL, 0, args_out, NULL);
}

/**
 * @brief HTTP handler serving GraphQL requests over POST.
 * @details Executes the request body via cwist_graphql_execute() and writes
 *          the JSON response. Non-POST requests or execution failures yield a
 *          400 status with an error body. The Content-Type header is always
 *          set to application/json.
 * @param schema Schema used to resolve the request.
 * @param req Incoming HTTP request (must use POST).
 * @param res Response object receiving status, body, and headers.
 */
void cwist_graphql_serve(cwist_graphql_schema_t *schema, cwist_http_request *req,
                         cwist_http_response *res) {
    if (!schema || !req || !res || req->method != CWIST_HTTP_POST) {
        if (res) res->status_code = CWIST_HTTP_BAD_REQUEST;
        return;
    }

    cwist_sstring *json = NULL;
    const char *body = req->body ? req->body->data : NULL;
    size_t body_len = req->body ? req->body->size : 0;

    if (!body || body_len > CWIST_GRAPHQL_MAX_REQUEST_SIZE ||
        (body_len > 0 && memchr(body, '\0', body_len) != NULL) ||
        cwist_graphql_execute(schema, body, &json).error.err_i16 != 0) {
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        cwist_sstring_assign(res->body, "{\"errors\":[{\"message\":\"invalid GraphQL request\"}]}");
    } else {
        cwist_error_t body_err = cwist_sstring_assign_len(res->body, json->data, json->size);
        cwist_sstring_destroy(json);
        if (!cwist_error_is_ok(&body_err)) {
            cwist_error_dispose(&body_err);
            res->status_code = CWIST_HTTP_INTERNAL_ERROR;
            return;
        }
        cwist_error_dispose(&body_err);
        res->status_code = CWIST_HTTP_OK;
    }
    cwist_error_t header_err =
        cwist_http_header_add(&res->headers, "Content-Type", "application/json");
    if (!cwist_error_is_ok(&header_err)) {
        cwist_error_dispose(&header_err);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    cwist_error_dispose(&header_err);
}
