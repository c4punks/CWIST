/**
 * @file template.c
 * @brief HTML templates.
 */
#include "util.h"

static const char *error_name(cwist_template_error_code_t code) {
    switch (code) {
        case CWIST_TEMPLATE_ERROR_NONE: break;
        case CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT: return "INVALID_ARGUMENT";
        case CWIST_TEMPLATE_ERROR_UNCLOSED_TAG: return "UNCLOSED_TAG";
        case CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK: return "UNCLOSED_BLOCK";
        case CWIST_TEMPLATE_ERROR_DEPTH: return "DEPTH";
        case CWIST_TEMPLATE_ERROR_IO: return "IO";
        case CWIST_TEMPLATE_ERROR_NO_MEMORY: return "NO_MEMORY";
        case CWIST_TEMPLATE_ERROR_FORBIDDEN: return "FORBIDDEN";
    }
    return "UNKNOWN";
}

/* Throw an Error with the members code, offset and, for a file, file. */
static void throw_template_error(napi_env env, const cwist_template_error_t *error) {
    char text[sizeof(error->file_path) + 128];
    napi_value code, message, offset, file, object;
    bool has_file = error->file_path[0] != '\0';
    snprintf(text, sizeof(text), "cannot render the template: %s at byte %zu%s%s",
             error_name(error->code), error->byte_offset, has_file ? " of " : "", error->file_path);
    bool ok =
        napi_create_string_utf8(env, error_name(error->code), NAPI_AUTO_LENGTH, &code) == napi_ok &&
        napi_create_string_utf8(env, text, NAPI_AUTO_LENGTH, &message) == napi_ok &&
        napi_create_double(env, (double)error->byte_offset, &offset) == napi_ok &&
        napi_create_error(env, code, message, &object) == napi_ok &&
        napi_set_named_property(env, object, "offset", offset) == napi_ok;
    if (ok && has_file) {
        ok = napi_create_string_utf8(env, error->file_path, NAPI_AUTO_LENGTH, &file) == napi_ok &&
             napi_set_named_property(env, object, "file", file) == napi_ok;
    }
    if (!ok || napi_throw(env, object) != napi_ok) throw_error(env, text);
}

/* renderTemplate(isFile, source, data, includeRoot) -> text. source is a path
 * or the template, data is JSON, and an empty includeRoot sets no root. */
static napi_value render_template(napi_env env, napi_callback_info info) {
    napi_value argv[4], out = NULL;
    bool is_file = false;
    if (!get_args(env, info, 4, argv)) return NULL;
    NAPI_OK(env, napi_get_value_bool(env, argv[0], &is_file));
    char *source = get_text(env, argv[1]);
    char *data = source ? get_text(env, argv[2]) : NULL;
    char *root = data ? get_text(env, argv[3]) : NULL;
    cJSON *context = root ? cJSON_Parse(data) : NULL;
    if (root && !context) throw_error(env, "cwist: cannot read the template data");
    if (context) {
        cwist_template_error_t error = {0};
        cwist_sstring *text;
        if (root[0]) {
            text = is_file ? cwist_template_render_file_rooted(source, context, root, &error)
                           : cwist_template_render_rooted(source, context, root, &error);
        } else {
            text = is_file ? cwist_template_render_file_ex(source, context, &error)
                           : cwist_template_render_ex(source, context, &error);
        }
        if (text) {
            napi_create_string_utf8(env, text->data ? text->data : "", NAPI_AUTO_LENGTH, &out);
            cwist_sstring_destroy(text);
        } else {
            throw_template_error(env, &error);
        }
    }
    cJSON_Delete(context);
    free(root);
    free(data);
    free(source);
    return out;
}

bool register_template(napi_env env, napi_value exports) {
    const napi_property_descriptor functions[] = {
        {"renderTemplate", NULL, render_template, NULL, NULL, NULL, napi_enumerable, NULL},
    };
    return define_functions(env, exports, functions, sizeof(functions) / sizeof(functions[0]));
}
