/**
 * @file util.h
 * @brief Helpers shared by the sources of the addon: errors and arguments.
 */
#ifndef CWIST_JS_UTIL_H
#define CWIST_JS_UTIL_H

#include <node_api.h>

#include "cwist.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Each of these adds the functions of one source file to @p exports. */
bool register_app_realtime(napi_env env, napi_value exports);
bool register_client(napi_env env, napi_value exports);
bool register_cookie(napi_env env, napi_value exports);
bool register_core_extra(napi_env env, napi_value exports);
bool register_db(napi_env env, napi_value exports);
bool register_health(napi_env env, napi_value exports);
bool register_http3(napi_env env, napi_value exports);
bool register_jwt(napi_env env, napi_value exports);
bool register_messaging(napi_env env, napi_value exports);
bool register_platform(napi_env env, napi_value exports);
bool register_realtime(napi_env env, napi_value exports);
bool register_schema(napi_env env, napi_value exports);
bool register_security(napi_env env, napi_value exports);
bool register_server_extra(napi_env env, napi_value exports);
bool register_template(napi_env env, napi_value exports);

/* Internal handle unwrappers shared across addon translation units (not exported to JS). */
cwist_app *unwrap_app(napi_env env, napi_value value);
cwist_http_client *unwrap_http_client(napi_env env, napi_value value);
cwist_db_pool_t *unwrap_db_pool(napi_env env, napi_value value);
cwist_graphql_ws_t *unwrap_graphql_ws(napi_env env, napi_value value);
bool in_memory_dispatch(void);

static inline napi_value throw_error(napi_env env, const char *message) {
    bool pending = false;
    napi_is_exception_pending(env, &pending);
    if (!pending) napi_throw_error(env, NULL, message);
    return NULL;
}

#define NAPI_OK(env, call) \
    do { \
        if ((call) != napi_ok) return throw_error((env), "cwist: Node-API call failed: " #call); \
    } while (0)

static inline bool take_error(cwist_error_t err) {
    bool failed = !cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    return failed;
}

static inline bool get_args(napi_env env, napi_callback_info info, size_t want, napi_value *argv) {
    size_t argc = want;
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < want) {
        throw_error(env, "cwist: wrong number of arguments");
        return false;
    }
    return true;
}

/* Wrap a native pointer in a JS object carrying a unique 128-bit type tag. */
static inline napi_status make_handle(napi_env env, void *data, napi_finalize finalize_cb,
                                      const napi_type_tag *tag, napi_value *out) {
    if (!data || !tag || !out) return napi_invalid_arg;
    napi_value obj = NULL;
    napi_status st = napi_create_object(env, &obj);
    if (st != napi_ok) return st;
    st = napi_type_tag_object(env, obj, tag);
    if (st != napi_ok) return st;
    st = napi_wrap(env, obj, data, finalize_cb, NULL, NULL);
    if (st != napi_ok) return st;
    *out = obj;
    return napi_ok;
}

static inline void *get_handle_ex(napi_env env, napi_value value, const napi_type_tag *tag,
                                  const char *msg, bool type_error) {
    napi_valuetype type = napi_undefined;
    bool matches = false;
    void *data = NULL;
    if (napi_typeof(env, value, &type) == napi_ok && type == napi_object &&
        napi_check_object_type_tag(env, value, tag, &matches) == napi_ok && matches &&
        napi_unwrap(env, value, &data) == napi_ok && data) {
        return data;
    }
    bool pending = false;
    napi_is_exception_pending(env, &pending);
    if (!pending) {
        if (type_error) napi_throw_type_error(env, NULL, msg);
        else napi_throw_error(env, NULL, msg);
    }
    return NULL;
}

static inline void *get_handle(napi_env env, napi_value value, const napi_type_tag *tag) {
    return get_handle_ex(env, value, tag, "cwist: not a native handle", false);
}

/* Copy a string argument; the caller frees it. */
static inline char *get_string(napi_env env, napi_value value, bool is_latin1) {
    size_t len = 0;
    napi_status st = is_latin1 ? napi_get_value_string_latin1(env, value, NULL, 0, &len)
                               : napi_get_value_string_utf8(env, value, NULL, 0, &len);
    char *out = st == napi_ok ? malloc(len + 1) : NULL;
    if (out) {
        st = is_latin1 ? napi_get_value_string_latin1(env, value, out, len + 1, &len)
                       : napi_get_value_string_utf8(env, value, out, len + 1, &len);
        if (st != napi_ok) {
            free(out);
            out = NULL;
        }
    }
    if (!out) throw_error(env, "cwist: cannot read a string argument");
    return out;
}

/* Like get_string() in UTF-8, and refuses text that C would cut at a NUL. */
static inline char *get_text(napi_env env, napi_value value) {
    size_t len = 0;
    char *out = NULL;
    if (napi_get_value_string_utf8(env, value, NULL, 0, &len) == napi_ok) {
        out = get_string(env, value, false);
        if (out && strlen(out) != len) {
            free(out);
            napi_throw_type_error(env, NULL, "the text must not contain a NUL character");
            return NULL;
        }
        return out;
    }
    throw_error(env, "cwist: cannot read a string argument");
    return NULL;
}

/* Like get_string() in Latin-1, and refuses text that C would cut at a NUL. */
static inline char *get_latin1_text(napi_env env, napi_value value) {
    size_t len = 0;
    if (napi_get_value_string_latin1(env, value, NULL, 0, &len) == napi_ok) {
        char *out = get_string(env, value, true);
        if (out && strlen(out) != len) {
            free(out);
            napi_throw_type_error(env, NULL, "the text must not contain a NUL character");
            return NULL;
        }
        return out;
    }
    throw_error(env, "cwist: cannot read a string argument");
    return NULL;
}

/* Define @p functions on @p exports. */
static inline bool define_functions(napi_env env, napi_value exports,
                                    const napi_property_descriptor *functions, size_t count) {
    return napi_define_properties(env, exports, count, functions) == napi_ok;
}

#endif
