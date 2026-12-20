#include "cwist/core/template/template.h"
#include <cwist/core/mem/alloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <stdbool.h>
#include <limits.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/**
 * @file template.c
 * @brief Minimal template renderer supporting variable substitution and simple control flow.
 */

/** @brief Shared step and output-byte budget across a render tree. */
typedef struct {
    size_t remaining_steps;
    size_t output_bytes;
    size_t max_output_bytes;
} template_budget;

/** @brief Control-block terminator expected by the active recursive render frame. */
typedef enum {
    TAG_NONE = 0,
    TAG_ENDIF,
    TAG_ENDFOR
} template_end_kind;

/** @brief Lexical loop-variable binding chain to avoid deep-cloning context. */
typedef struct template_scope {
    const char *name;
    const cJSON *value;
    const struct template_scope *parent;
} template_scope;

/** @brief Per-frame render state shared or scoped across recursive calls. */
typedef struct {
    const char *base_dir;
    template_budget *budget;
    template_end_kind expected_end;
    bool allow_else;
} template_state;

/** @brief Forward declarations for recursive block and file rendering. */
static cwist_sstring *render_internal(const char **template_str, const cJSON *context,
                                      const template_scope *scope, int depth,
                                      const template_state *state);
static cwist_sstring *render_file_internal(const char *file_path, const cJSON *context,
                                           const template_scope *scope, int depth,
                                           template_budget *budget);

/** @brief Maximum nesting depth for includes/control structures. */
#define CWIST_TEMPLATE_MAX_DEPTH 32

/** @brief Maximum expansion steps across a single render call. */
#define CWIST_TEMPLATE_MAX_STEPS 1000000u

/** @brief Maximum rendered output bytes across a single render call. */
#define CWIST_TEMPLATE_MAX_OUTPUT_BYTES (64u * 1024u * 1024u)

/** @brief Maximum template file size loaded from disk. */
#define CWIST_TEMPLATE_MAX_FILE_BYTES (16u * 1024u * 1024u)

/**
 * @brief Extract the directory component of a file path into a caller-supplied buffer.
 *
 * The result always ends without a trailing separator and is never empty: a
 * path with no directory component (e.g. "file.html") produces ".".  The
 * buffer is always NUL-terminated even when the path is longer than buf_len.
 *
 * @param path   Source file path.
 * @param buf    Output buffer to write the directory into.
 * @param buf_len Size of buf, including the NUL terminator slot.
 */
static void path_dirname(const char *path, char *buf, size_t buf_len) {
    if (!path || buf_len == 0) return;

    const char *last = NULL;
    for (const char *p = path; *p; p++) {
        if (*p == '/' || *p == '\\') last = p;
    }

    if (!last) {
        /* No separator found - directory is the current directory. */
        if (buf_len >= 2) {
            buf[0] = '.';
            buf[1] = '\0';
        } else {
            buf[0] = '\0';
        }
        return;
    }

    size_t len = (size_t)(last - path);
    if (len == 0) {
        /* Path starts with a separator, e.g. "/file.html". */
        len = 1;
    }
    if (len >= buf_len) len = buf_len - 1;
    memcpy(buf, path, len);
    buf[len] = '\0';
}

/**
 * @brief Resolve an include path against a base directory.
 *
 * Absolute paths (starting with '/' or a drive letter on Windows) are
 * returned unchanged.  Relative paths are prefixed with base_dir.  The
 * resulting path is written into buf and is always NUL-terminated.
 *
 * @param base_dir Directory of the including file (may be NULL or empty).
 * @param include_path The path token from the {% include "..." %} tag.
 * @param buf    Output buffer for the resolved path.
 * @param buf_len Size of buf.
 */
static bool resolve_include_path(const char *base_dir, const char *include_path,
                                 char *buf, size_t buf_len) {
    if (!include_path || buf_len == 0) {
        if (buf_len > 0) buf[0] = '\0';
        return false;
    }

    int n;
    /* Absolute path: use as-is. */
    if (include_path[0] == '/' || include_path[0] == '\\' ||
        (include_path[0] != '\0' && include_path[1] == ':')) {
        n = snprintf(buf, buf_len, "%s", include_path);
    } else if (base_dir && base_dir[0] != '\0' &&
               !(base_dir[0] == '.' && base_dir[1] == '\0')) {
        /* Relative path: prepend base_dir when available. */
        n = snprintf(buf, buf_len, "%s/%s", base_dir, include_path);
    } else {
        n = snprintf(buf, buf_len, "%s", include_path);
    }
    if (n < 0 || (size_t)n >= buf_len) {
        buf[0] = '\0';
        return false;
    }
    return true;
}

/**
 * @brief HTML-escape a string into an output buffer.
 */
static void html_escape(const char *value, char *out, size_t out_len) {
    if (!value || out_len == 0) return;
    size_t i, j;
    for (i = 0, j = 0; value[i] && j < out_len - 1; i++) {
        const char *repl = NULL;
        switch (value[i]) {
            case '&': repl = "&amp;"; break;
            case '<': repl = "&lt;"; break;
            case '>': repl = "&gt;"; break;
            case '"': repl = "&quot;"; break;
            case '\'': repl = "&#39;"; break;
            default: break;
        }
        if (repl) {
            size_t rlen = strlen(repl);
            if (j + rlen >= out_len) break;
            memcpy(out + j, repl, rlen);
            j += rlen;
        } else {
            out[j++] = value[i];
        }
    }
    out[j] = '\0';
}

/**
 * @brief Apply a simple filter to a string value in-place into a fixed buffer.
 * Supported filters: upper, lower, escape, trim, length, default(arg).
 * @param value Input string.
 * @param filter Filter name (may include an argument, e.g. "default(n/a)").
 * @param out Output buffer.
 * @param out_len Output buffer size.
 */
static void apply_filter(const char *value, const char *filter, char *out, size_t out_len) {
    if (!filter || out_len == 0) return;
    if (strcmp(filter, "upper") == 0) {
        size_t i;
        for (i = 0; i < out_len - 1 && value && value[i]; i++)
            out[i] = (char)toupper((unsigned char)value[i]);
        out[i] = '\0';
    } else if (strcmp(filter, "lower") == 0) {
        size_t i;
        for (i = 0; i < out_len - 1 && value && value[i]; i++)
            out[i] = (char)tolower((unsigned char)value[i]);
        out[i] = '\0';
    } else if (strcmp(filter, "escape") == 0 || strcmp(filter, "e") == 0) {
        html_escape(value, out, out_len);
    } else if (strcmp(filter, "trim") == 0) {
        if (!value || value[0] == '\0') {
            out[0] = '\0';
            return;
        }
        const char *s = value;
        while (isspace((unsigned char)*s)) s++;
        /* Guard against all-whitespace input: s may have advanced past the
         * last character, making e = value + vlen - 1 < s. */
        size_t vlen = strlen(value);
        const char *e = value + vlen - 1;
        while (e > s && isspace((unsigned char)*e)) e--;
        size_t len = (s > e) ? 0 : (size_t)(e - s + 1);
        if (len >= out_len) len = out_len - 1;
        memcpy(out, s, len);
        out[len] = '\0';
    } else if (strcmp(filter, "length") == 0 || strcmp(filter, "len") == 0) {
        snprintf(out, out_len, "%zu", value ? strlen(value) : 0);
    } else if (strncmp(filter, "default", 7) == 0) {
        const char *arg = NULL;
        const char *lp = strchr(filter, '(');
        const char *rp = strrchr(filter, ')');
        if (lp && rp && rp > lp) {
            arg = lp + 1;
        }
        if (value && value[0]) {
            snprintf(out, out_len, "%s", value);
        } else if (arg) {
            size_t arg_len = (size_t)(rp - arg);
            if (arg_len >= out_len) arg_len = out_len - 1;
            memcpy(out, arg, arg_len);
            out[arg_len] = '\0';
        } else {
            out[0] = '\0';
        }
    } else {
        if (value) {
            snprintf(out, out_len, "%s", value);
        } else {
            out[0] = '\0';
        }
    }
}

/**
 * @brief Resolve a value from the current JSON context using dotted lookup syntax.
 * @param context Current object/array context used for template expansion.
 * @param key Dot-separated key path, or "." for the current loop item.
 * @return Matching cJSON node, or NULL when the path cannot be resolved.
 */
static const cJSON *get_value_from_context(const cJSON *context, const template_scope *scope,
                                           const char *key) {
    if (!key) return NULL;

    // Handle the special case of "." referring to the current context in a loop
    if (strcmp(key, ".") == 0) {
        return context;
    }
    if (!context && !scope) return NULL;

    char *key_copy = cwist_strdup(key);
    if (!key_copy) return NULL;
    char *ptr_to_free = key_copy;
    char *saveptr = NULL;
    char *token = strtok_r(key_copy, ".", &saveptr);
    const cJSON *current = NULL;

    if (token != NULL) {
        bool found_in_scope = false;
        for (const template_scope *s = scope; s; s = s->parent) {
            if (s->name && strcasecmp(s->name, token) == 0) {
                current = s->value;
                found_in_scope = true;
                break;
            }
        }
        if (!found_in_scope) {
            current = cJSON_IsObject(context) ? cJSON_GetObjectItem(context, token) : NULL;
        }
        while (current && (token = strtok_r(NULL, ".", &saveptr)) != NULL) {
            if (!cJSON_IsObject(current)) {
                current = NULL;
                break;
            }
            current = cJSON_GetObjectItem(current, token);
        }
    }

    cwist_free(ptr_to_free);
    return current;
}

static bool budget_consume_step(template_budget *budget) {
    if (!budget) return true;
    if (budget->remaining_steps == 0) return false;
    budget->remaining_steps--;
    return true;
}

static bool budget_consume_bytes(template_budget *budget, size_t len) {
    if (!budget) return true;
    if (budget->output_bytes > budget->max_output_bytes ||
        len > budget->max_output_bytes - budget->output_bytes) {
        return false;
    }
    budget->output_bytes += len;
    return true;
}

static bool template_append_len(cwist_sstring *output, const char *data, size_t len) {
    cwist_error_t err = cwist_sstring_append_len(output, data, len);
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    return ok;
}

static bool template_append_budget_len(cwist_sstring *output, const char *data, size_t len,
                                       template_budget *budget) {
    if (!budget_consume_bytes(budget, len)) return false;
    return template_append_len(output, data, len);
}

static bool template_append_budget(cwist_sstring *output, const char *text,
                                   template_budget *budget) {
    if (!text) return true;
    return template_append_budget_len(output, text, strlen(text), budget);
}

static bool append_block(cwist_sstring *output, const char *block, const cJSON *context,
                         const template_scope *scope, int depth, const template_state *state,
                         template_end_kind expected_end, bool allow_else) {
    if (!budget_consume_step(state->budget)) return false;
    template_state block_state = *state;
    block_state.expected_end = expected_end;
    block_state.allow_else = allow_else;
    cwist_sstring *rendered = render_internal(&block, context, scope, depth, &block_state);
    if (!rendered) return false;
    bool ok = template_append_len(output, rendered->data ? rendered->data : "", rendered->size);
    cwist_sstring_destroy(rendered);
    return ok;
}

/**
 * @brief Recursively render a template string until the current control block ends.
 * @param template_str Cursor into the template source; advanced as tags are consumed.
 * @param context JSON context used for variable lookups and loop bindings.
 * @param scope Lexical loop-variable binding chain; may be NULL.
 * @param depth Current recursion depth.
 * @param state Frame state holding base_dir, shared budget, and expected block end.
 * @return Newly allocated rendered string fragment, or NULL on invalid input.
 */
static cwist_sstring *render_internal(const char **template_str, const cJSON *context,
                                      const template_scope *scope, int depth,
                                      const template_state *state) {
    if (!template_str || !*template_str || !state || depth > CWIST_TEMPLATE_MAX_DEPTH) return NULL;

    cwist_sstring *output = cwist_sstring_create();
    if (!output) return NULL;
    const char *p = *template_str;
    const char *start = p;

    while (*p) {
        if (p[0] == '{' && p[1] == '#') {
            /* Comment: {# ... #} -- skip silently. */
            if (!template_append_budget_len(output, start, (size_t)(p - start), state->budget))
                goto fail;
            p += 2;
            while (*p && !(p[0] == '#' && p[1] == '}')) p++;
            if (!*p) goto fail;
            p += 2;
            start = p;
            continue;
        }
        if (p[0] == '{' && (p[1] == '{' || p[1] == '%')) {
            /* Append text since last tag */
            if (!template_append_budget_len(output, start, (size_t)(p - start), state->budget))
                goto fail;

            if (p[1] == '{') { /* Variable: {{ key [| filter] }} */
                p += 2;
                const char *var_start = p;
                while (*p && (p[0] != '}' || p[1] != '}')) p++;
                if (p[0] != '}' || p[1] != '}') goto fail;

                char var_buf[256] = {0};
                size_t var_len = (size_t)(p - var_start);
                if (var_len >= sizeof(var_buf)) goto fail;
                memcpy(var_buf, var_start, var_len);

                char *trimmed_var = var_buf;
                while (isspace((unsigned char)*trimmed_var)) trimmed_var++;
                char *end = trimmed_var + strlen(trimmed_var);
                while (end > trimmed_var && isspace((unsigned char)end[-1])) *--end = '\0';

                char *filter = NULL;
                char *pipe = strstr(trimmed_var, "|");
                if (pipe) {
                    char *ve = pipe;
                    while (ve > trimmed_var && isspace((unsigned char)ve[-1])) *--ve = '\0';
                    *pipe = '\0';
                    filter = pipe + 1;
                    while (isspace((unsigned char)*filter)) filter++;
                    char *fe = filter + strlen(filter);
                    while (fe > filter && isspace((unsigned char)fe[-1])) *--fe = '\0';
                }

                const cJSON *value = get_value_from_context(context, scope, trimmed_var);
                if (value) {
                    char num_str[64] = {0};
                    const char *raw = NULL;
                    if (cJSON_IsString(value)) {
                        raw = value->valuestring;
                    } else if (cJSON_IsNumber(value)) {
                        snprintf(num_str, sizeof(num_str), "%g", value->valuedouble);
                        raw = num_str;
                    } else if (cJSON_IsTrue(value)) {
                        raw = "true";
                    } else if (cJSON_IsFalse(value)) {
                        raw = "false";
                    }
                    if (raw) {
                        if (filter) {
                            char filtered[512] = {0};
                            apply_filter(raw, filter, filtered, sizeof(filtered));
                            if (!template_append_budget(output, filtered, state->budget)) goto fail;
                        } else {
                            if (!template_append_budget(output, raw, state->budget)) goto fail;
                        }
                    }
                }
                p += 2;
                start = p;

            } else if (p[1] == '%') { /* Tag: {% ... %} */
                p += 2;
                const char *tag_start = p;
                while (*p && (p[0] != '%' || p[1] != '}')) p++;
                if (p[0] != '%' || p[1] != '}') goto fail;

                char tag[256] = {0};
                size_t tag_len = (size_t)(p - tag_start);
                if (tag_len >= sizeof(tag)) goto fail;
                memcpy(tag, tag_start, tag_len);

                char *tag_saveptr = NULL;
                char *cmd = strtok_r(tag, " \t\r\n", &tag_saveptr);
                if (!cmd) {
                    p += 2;
                    start = p;
                    continue;
                }

                if (strcmp(cmd, "if") == 0) {
                    char *tok = strtok_r(NULL, " \t\r\n", &tag_saveptr);
                    bool negate = false;
                    if (tok && strcmp(tok, "not") == 0) {
                        negate = true;
                        tok = strtok_r(NULL, " \t\r\n", &tag_saveptr);
                    }
                    const cJSON *val = tok ? get_value_from_context(context, scope, tok) : NULL;
                    bool cond = false;
                    if (val) {
                        cond = cJSON_IsTrue(val) ||
                               (cJSON_IsString(val) && strlen(val->valuestring) > 0) ||
                               (cJSON_IsObject(val) && cJSON_GetArraySize(val) > 0) ||
                               (cJSON_IsArray(val) && cJSON_GetArraySize(val) > 0) ||
                               (cJSON_IsNumber(val) && val->valuedouble != 0);
                    }
                    if (negate) cond = !cond;

                    const char *block_start = p + 2;
                    const char *else_pos = NULL;
                    const char *block_end = NULL;
                    const char *scan = block_start;
                    int nested = 0;
                    while (*scan) {
                        if (scan[0] == '{' && scan[1] == '%') {
                            const char *inner_end = strstr(scan + 2, "%}");
                            if (!inner_end) goto fail;
                            const char *inner = scan + 2;
                            while (isspace((unsigned char)*inner)) inner++;
                            if (strncmp(inner, "if ", 3) == 0 || strncmp(inner, "if\t", 3) == 0 ||
                                strncmp(inner, "if\r", 3) == 0 || strncmp(inner, "if\n", 3) == 0) {
                                nested++;
                            } else if (strncmp(inner, "endif", 5) == 0 &&
                                       (inner[5] == ' ' || inner[5] == '\t' || inner[5] == '\r' ||
                                        inner[5] == '\n' || inner[5] == '%')) {
                                if (nested == 0) {
                                    block_end = scan;
                                    break;
                                }
                                nested--;
                            } else if (nested == 0 && strncmp(inner, "else", 4) == 0 &&
                                       (inner[4] == ' ' || inner[4] == '\t' || inner[4] == '\r' ||
                                        inner[4] == '\n' || inner[4] == '%')) {
                                if (else_pos) goto fail;
                                else_pos = scan;
                            }
                            scan = inner_end + 2;
                            continue;
                        }
                        scan++;
                    }
                    if (!block_end) goto fail;

                    const char *branch = NULL;
                    bool branch_allow_else = false;
                    if (cond) {
                        branch = block_start;
                        branch_allow_else = (else_pos != NULL);
                    } else if (else_pos) {
                        const char *else_close = strstr(else_pos, "%}");
                        if (!else_close) goto fail;
                        branch = else_close + 2;
                    }
                    if (branch) {
                        if (depth >= CWIST_TEMPLATE_MAX_DEPTH) goto fail;
                        if (!append_block(output, branch, context, scope, depth + 1, state,
                                          TAG_ENDIF, branch_allow_else)) {
                            goto fail;
                        }
                    }

                    const char *endif_close = strstr(block_end, "%}");
                    if (!endif_close) goto fail;
                    p = endif_close + 2;
                    start = p;

                } else if (strcmp(cmd, "for") == 0) {
                    char *item_name = strtok_r(NULL, " \t\r\n", &tag_saveptr);
                    strtok_r(NULL, " \t\r\n", &tag_saveptr); /* "in" */
                    char *array_name = strtok_r(NULL, " \t\r\n", &tag_saveptr);

                    const cJSON *array = (array_name && (context || scope))
                                             ? get_value_from_context(context, scope, array_name)
                                             : NULL;

                    const char *block_start = p + 2;
                    /* Scan for the matching endfor, counting nested for tags
                     * so that {% for %}...{% for %}...{% endfor %}...{% endfor %}
                     * is handled correctly. */
                    const char *block_end = NULL;
                    {
                        const char *scan = block_start;
                        int nested = 0;
                        while (*scan) {
                            if (scan[0] == '{' && scan[1] == '%') {
                                const char *inner_end = strstr(scan + 2, "%}");
                                if (!inner_end) goto fail;
                                const char *inner = scan + 2;
                                while (isspace((unsigned char)*inner)) inner++;
                                if (strncmp(inner, "for ", 4) == 0 ||
                                    strncmp(inner, "for\t", 4) == 0 ||
                                    strncmp(inner, "for\r", 4) == 0 ||
                                    strncmp(inner, "for\n", 4) == 0) {
                                    nested++;
                                } else if (strncmp(inner, "endfor", 6) == 0 &&
                                           (inner[6] == ' ' || inner[6] == '\t' ||
                                            inner[6] == '\r' || inner[6] == '\n' ||
                                            inner[6] == '%')) {
                                    if (nested == 0) {
                                        block_end = scan;
                                        break;
                                    }
                                    nested--;
                                }
                                scan = inner_end + 2;
                                continue;
                            }
                            scan++;
                        }
                    }
                    if (!block_end) goto fail;

                    if (item_name && cJSON_IsArray(array)) {
                        if (depth >= CWIST_TEMPLATE_MAX_DEPTH) goto fail;
                        /* Bind the loop variable in a lexical scope chain
                         * instead of deep-cloning context on every iteration. */
                        const cJSON *item;
                        cJSON_ArrayForEach(item, array) {
                            const template_scope loop_scope = {
                                .name = item_name,
                                .value = item,
                                .parent = scope,
                            };
                            if (!append_block(output, block_start, context, &loop_scope, depth + 1,
                                              state, TAG_ENDFOR, false)) {
                                goto fail;
                            }
                        }
                    }
                    const char *endfor_close = strstr(block_end, "%}");
                    if (!endfor_close) goto fail;
                    p = endfor_close + 2;
                    start = p;

                } else if (strcmp(cmd, "include") == 0) {
                    char *path = strtok_r(NULL, " \t\r\n", &tag_saveptr);
                    if (path) {
                        while (isspace((unsigned char)*path)) path++;
                        char *end = path + strlen(path);
                        while (end > path &&
                               (isspace((unsigned char)end[-1]) || end[-1] == '"' ||
                                end[-1] == '\'')) {
                            *--end = '\0';
                        }
                        if (path[0] == '"' || path[0] == '\'') path++;
                        if (path[0]) {
                            if (!budget_consume_step(state->budget)) goto fail;
                            /* Resolve the include path against the directory of
                             * the including file so that relative paths work
                             * regardless of the process working directory. */
                            char *resolved = (char *)cwist_alloc(PATH_MAX);
                            if (!resolved) goto fail;
                            if (!resolve_include_path(state->base_dir, path, resolved, PATH_MAX)) {
                                cwist_free(resolved);
                                goto fail;
                            }
                            cwist_sstring *included = render_file_internal(
                                resolved, context, scope, depth + 1, state->budget);
                            cwist_free(resolved);
                            if (!included) goto fail;
                            bool appended = template_append_len(
                                output, included->data ? included->data : "", included->size);
                            cwist_sstring_destroy(included);
                            if (!appended) goto fail;
                        }
                    }
                    p += 2;
                    start = p;

                } else if (strcmp(cmd, "else") == 0) {
                    if (state->allow_else) {
                        *template_str = p + 2;
                        return output;
                    }
                    goto fail;
                } else if (strcmp(cmd, "endif") == 0) {
                    if (state->expected_end == TAG_ENDIF) {
                        *template_str = p + 2;
                        return output;
                    }
                    goto fail;
                } else if (strcmp(cmd, "endfor") == 0) {
                    if (state->expected_end == TAG_ENDFOR) {
                        *template_str = p + 2;
                        return output;
                    }
                    goto fail;
                } else {
                    p += 2;
                    start = p;
                }
            }
        } else {
            p++;
        }
    }

    if (!template_append_budget_len(output, start, (size_t)(p - start), state->budget)) goto fail;
    *template_str = p;
    return output;

fail:
    cwist_sstring_destroy(output);
    return NULL;
}

/**
 * @brief Render an in-memory template string against a JSON context object.
 *
 * Include paths in an in-memory template have no directory origin, so relative
 * includes resolve against the process working directory (same as before this
 * change).  Use cwist_template_render_file() when file-relative includes are
 * needed.
 *
 * @param template_str Template source to render.
 * @param context JSON object supplying values for substitutions and control flow.
 * @return Heap-allocated rendered output, or NULL on failure.
 */
cwist_sstring *cwist_template_render(const char *template_str, const cJSON *context) {
    template_budget budget = {CWIST_TEMPLATE_MAX_STEPS, 0, CWIST_TEMPLATE_MAX_OUTPUT_BYTES};
    const template_state state = {NULL, &budget, TAG_NONE, false};
    const char *p = template_str;
    return render_internal(&p, context, NULL, 0, &state);
}

/**
 * @brief Load a template file from disk and render it against a JSON context.
 *
 * The directory of file_path is used as the base for resolving relative
 * {% include "..." %} paths inside the template, so partials can be placed
 * next to the template that includes them without depending on the process
 * working directory.
 *
 * @param file_path Path to the template file to open.
 * @param context JSON object supplying values for substitutions and control flow.
 * @return Heap-allocated rendered output, or NULL when file IO or rendering fails.
 */
static cwist_sstring *render_file_internal(const char *file_path, const cJSON *context,
                                           const template_scope *scope, int depth,
                                           template_budget *budget) {
    if (!file_path || depth > CWIST_TEMPLATE_MAX_DEPTH) return NULL;
    FILE *f = fopen(file_path, "rb");
    if (!f) {
        perror("Failed to open template file");
        return NULL;
    }

    long len;
    if (fseek(f, 0, SEEK_END) != 0 || (len = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    if ((unsigned long)len > CWIST_TEMPLATE_MAX_FILE_BYTES) {
        fclose(f);
        return NULL;
    }

    char *template_str CWIST_DEFER_FREE = cwist_alloc((size_t)len + 1);
    if (!template_str) {
        fclose(f);
        return NULL;
    }

    size_t read_len = fread(template_str, 1, (size_t)len, f);
    bool read_failed = (read_len < (size_t)len && ferror(f));
    if (fclose(f) != 0 || read_failed) return NULL;
    template_str[read_len] = '\0';

    /* Extract the directory of this file so nested includes resolve relative
     * to it, not to the process working directory. */
    char *dir_buf = (char *)cwist_alloc(PATH_MAX);
    if (!dir_buf) return NULL;
    path_dirname(file_path, dir_buf, PATH_MAX);

    const template_state state = {dir_buf, budget, TAG_NONE, false};
    const char *p = template_str;
    cwist_sstring *rendered = render_internal(&p, context, scope, depth, &state);
    cwist_free(dir_buf);
    return rendered;
}

cwist_sstring *cwist_template_render_file(const char *file_path, const cJSON *context) {
    template_budget budget = {CWIST_TEMPLATE_MAX_STEPS, 0, CWIST_TEMPLATE_MAX_OUTPUT_BYTES};
    return render_file_internal(file_path, context, NULL, 0, &budget);
}
