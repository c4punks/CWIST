/**
 * @file cookie.c
 * @brief Cookie and Set-Cookie headers.
 */
#include "util.h"

typedef struct pair_list {
    napi_env env;
    napi_value array;
    uint32_t count;
    bool failed;
} pair_list;

static void add_pair(const char *name, const char *value, void *ctx) {
    pair_list *list = (pair_list *)ctx;
    const char *text[] = {name, value};
    for (size_t i = 0; i < 2 && !list->failed; i++) {
        napi_value item;
        list->failed =
            napi_create_string_utf8(list->env, text[i], NAPI_AUTO_LENGTH, &item) != napi_ok ||
            napi_set_element(list->env, list->array, list->count++, item) != napi_ok;
    }
}

/* parseCookies(header) -> [name, value, name, value, ...] */
static napi_value parse_cookies(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    pair_list list = {.env = env};
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_create_array(env, &list.array));
    char *header = get_string(env, argv[0], true);
    if (!header) return NULL;
    cwist_query_map *map = cwist_query_map_create();
    if (map) {
        cwist_cookie_parse(map, header);
        cwist_query_map_foreach(map, add_pair, &list);
        cwist_query_map_destroy(map);
    }
    free(header);
    if (!map || list.failed) return throw_error(env, "cwist: cannot read the cookies");
    return list.array;
}

/* formatCookie(name, value, path, domain, sameSite, expires, maxAge, httpOnly,
 * secure, partitioned) -> Set-Cookie value, or null when CWIST refuses it. An
 * empty string leaves an attribute out; a null value deletes the cookie, and
 * then expires and maxAge are not used. */
static napi_value format_cookie(napi_env env, napi_callback_info info) {
    enum { NAME, VALUE, PATH, DOMAIN, SAME_SITE, EXPIRES, TEXTS };
    napi_value argv[10], out = NULL;
    char *text[TEXTS] = {0};
    cwist_cookie_options opts = {0};
    bool partitioned = false;
    napi_valuetype value_type = napi_undefined;
    if (!get_args(env, info, 10, argv)) return NULL;
    NAPI_OK(env, napi_typeof(env, argv[VALUE], &value_type));
    NAPI_OK(env, napi_get_value_int32(env, argv[6], &opts.max_age_seconds));
    NAPI_OK(env, napi_get_value_bool(env, argv[7], &opts.http_only));
    NAPI_OK(env, napi_get_value_bool(env, argv[8], &opts.secure));
    NAPI_OK(env, napi_get_value_bool(env, argv[9], &partitioned));
    bool deletes = value_type == napi_null;
    cwist_http_response *res = NULL;
    for (int i = 0; i < TEXTS; i++) {
        if (i == VALUE && deletes) continue;
        text[i] = get_text(env, argv[i]);
        if (!text[i]) goto done;
    }
    opts.path = text[PATH][0] ? text[PATH] : NULL;
    opts.domain = text[DOMAIN][0] ? text[DOMAIN] : NULL;
    opts.same_site = text[SAME_SITE][0] ? text[SAME_SITE] : NULL;

    res = cwist_http_response_create();
    if (!res) {
        throw_error(env, "cwist_http_response_create failed");
        goto done;
    }
    bool ok;
    if (deletes && partitioned) {
        /* cwist_cookie_delete_ex() cannot write Partitioned, without which the
         * browser keeps the cookie. A date in the past deletes it as well. */
        opts.max_age_seconds = 0;
        ok = !take_error(
            cwist_cookie_set_ex(res, text[NAME], "", &opts, "Thu, 01 Jan 1970 00:00:00 GMT", true));
    } else if (deletes) {
        ok = cwist_cookie_delete_ex(res, text[NAME], &opts) == 0;
    } else {
        ok = !take_error(cwist_cookie_set_ex(res, text[NAME], text[VALUE], &opts,
                                             text[EXPIRES][0] ? text[EXPIRES] : NULL, partitioned));
    }
    const char *header = ok ? cwist_http_header_get(res->headers, "Set-Cookie") : NULL;
    if (header) {
        napi_create_string_latin1(env, header, NAPI_AUTO_LENGTH, &out);
    } else {
        napi_get_null(env, &out);
    }
done:
    cwist_http_response_destroy(res);
    for (int i = 0; i < TEXTS; i++) free(text[i]);
    return out;
}

bool register_cookie(napi_env env, napi_value exports) {
    const napi_property_descriptor functions[] = {
        {"parseCookies", NULL, parse_cookies, NULL, NULL, NULL, napi_enumerable, NULL},
        {"formatCookie", NULL, format_cookie, NULL, NULL, NULL, napi_enumerable, NULL},
    };
    return define_functions(env, exports, functions, sizeof(functions) / sizeof(functions[0]));
}
