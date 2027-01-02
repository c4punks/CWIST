#include "cwist/core/template/template.h"
#include "../../sys/file_confine.h"
#include <cwist/core/mem/alloc.h>
#include <cwist/sys/platform.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <limits.h>
#include <stdbool.h>
#if !defined(CWIST_BAREMETAL)
#include <errno.h>
#endif
#include "../utils/number_internal.h"

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#if defined(__GNUC__) || defined(__clang__)
#define TEMPLATE_NOINLINE __attribute__((noinline))
#else
#define TEMPLATE_NOINLINE
#endif

/**
 * @file template.c
 * @brief Minimal template renderer supporting variable substitution and simple control flow.
 */

typedef struct template_block_entry {
    char *name;
    char *content;
    char *file_path;
    char *base_dir;
    size_t content_offset;
    struct template_block_entry *next;
} template_block_entry;

/** @brief Shared step and output-byte budget across a render tree. */
typedef struct {
    size_t remaining_steps;
    size_t output_bytes;
    size_t max_output_bytes;
    size_t block_bytes;
    size_t max_block_bytes;
} template_budget;

/** @brief Command named by a {% ... %} tag. */
typedef enum {
    TAG_NONE,
    TAG_IF,
    TAG_ELIF,
    TAG_ELSE,
    TAG_ENDIF,
    TAG_FOR,
    TAG_ENDFOR,
    TAG_INCLUDE,
    TAG_EXTENDS,
    TAG_BLOCK,
    TAG_ENDBLOCK,
    TAG_RAW,
    TAG_ENDRAW
} template_tag_kind;

typedef struct template_source template_source;

/** @brief Parent-block lookup context for {{ block.super }} inside overrides. */
typedef struct template_super_ctx {
    const char *block_name;
    const template_block_entry *next_override;
    const char *base_body;
    const template_source *base_source;
    const struct template_super_ctx *parent;
} template_super_ctx;

/** @brief Original source and shared diagnostic for the current file/string. */
struct template_source {
    const char *text;
    size_t text_offset; /**< Base byte offset of text within file_path (0 for full source). */
    const char *file_path;
    const char *base_dir; /**< Directory used to resolve relative includes; may be NULL. */
    const char *include_root; /**< Canonical directory includes must stay in; NULL = any. */
    cwist_template_error_t *error;
    const template_block_entry *blocks;
    bool extends_allowed;
    template_budget *budget;
    template_tag_kind expected_end;
    bool allow_else;
    const template_super_ctx *super_ctx;
};

/** @brief Lexical loop-variable binding chain to avoid deep-cloning context. */
typedef struct template_scope {
    const char *name;
    const cJSON *value;
    const struct template_scope *parent;
} template_scope;

/** @brief Forward declarations for recursive block and file rendering. */
static cwist_sstring *render_internal(const char **template_str, const cJSON *context,
                                      const template_scope *scope, int depth,
                                      const template_source *source);
static cwist_sstring *render_file_internal(const char *file_path, const cJSON *context,
                                           const template_scope *scope, int depth,
                                           const template_source *parent, const char *include_tag,
                                           bool inherit_blocks);

/** @brief Maximum nesting depth for includes/control structures. */
#define CWIST_TEMPLATE_MAX_DEPTH 32

/** @brief Maximum expansion steps across a single render call. */
#define CWIST_TEMPLATE_MAX_STEPS 1000000u

/** @brief Maximum rendered output bytes across a single render call. */
#define CWIST_TEMPLATE_MAX_OUTPUT_BYTES (64u * 1024u * 1024u)

/** @brief Maximum cumulative copied block-override bytes across a render call. */
#define CWIST_TEMPLATE_MAX_BLOCK_BYTES (32u * 1024u * 1024u)

/** @brief Maximum template file size loaded from disk. */
#define CWIST_TEMPLATE_MAX_FILE_BYTES (16u * 1024u * 1024u)

/** @brief Separators between the words of a {% ... %} tag. */
#define TAG_DELIMS " \t\r\n"
/* Buffer sizes for one tag body, terminator included. */
#define TEMPLATE_MAX_VARIABLE 256
#define TEMPLATE_MAX_TAG 512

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
static bool resolve_include_path(const char *base_dir, const char *include_path, char *buf,
                                 size_t buf_len) {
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

static template_tag_kind classify_command(const char *cmd, size_t len) {
    static const struct {
        const char *name;
        template_tag_kind kind;
    } commands[] = {
        {"if", TAG_IF},           {"elif", TAG_ELIF},     {"else", TAG_ELSE},
        {"endif", TAG_ENDIF},     {"for", TAG_FOR},       {"endfor", TAG_ENDFOR},
        {"include", TAG_INCLUDE}, {"extends", TAG_EXTENDS}, {"block", TAG_BLOCK},
        {"endblock", TAG_ENDBLOCK}, {"raw", TAG_RAW},     {"endraw", TAG_ENDRAW},
    };
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        if (strlen(commands[i].name) == len && strncmp(cmd, commands[i].name, len) == 0)
            return commands[i].kind;
    }
    return TAG_NONE;
}

/** @brief Classify the command of a tag body (the text right after "{%"). */
static template_tag_kind tag_command(const char *body) {
    while (isspace((unsigned char)*body)) body++;
    return classify_command(body, strcspn(body, " \t\r\n%}"));
}

static const char *tag_type(const char *tag) {
    if (!tag || tag[0] != '{') return NULL;
    switch (tag[1]) {
        case '{': return "variable";
        case '%':
            switch (tag_command(tag + 2)) {
                case TAG_IF: return "if";
                case TAG_FOR: return "for";
                case TAG_INCLUDE: return "include";
                case TAG_EXTENDS: return "extends";
                case TAG_BLOCK: return "block";
                case TAG_RAW: return "raw";
                default: return "control";
            }
        default: return NULL;
    }
}

static void template_report_error(const template_source *source, const char *position,
                                  cwist_template_error_code_t code) {
    cwist_template_error_t *error = source->error;
    if (!error || error->code != CWIST_TEMPLATE_ERROR_NONE) return;
    error->code = code;
    error->byte_offset =
        source->text && position ? source->text_offset + (size_t)(position - source->text) : 0;
    error->tag_type = tag_type(position);
    snprintf(error->file_path, sizeof(error->file_path), "%s",
             source->file_path ? source->file_path : "");
}

/**
 * @brief Extract a quoted or unquoted path argument from the remainder of a tag.
 *
 * Preserves whitespace inside matching single or double quotes, and rejects
 * unterminated quotes, empty paths, or unexpected trailing tokens.
 */
static char *extract_tag_path(char *arg) {
    if (!arg) return NULL;
    while (isspace((unsigned char)*arg)) arg++;
    if (!*arg) return NULL;
    if (*arg == '"' || *arg == '\'') {
        char quote = *arg++;
        char *close = strchr(arg, quote);
        if (!close) return NULL;
        *close = '\0';
        char *trail = close + 1;
        while (isspace((unsigned char)*trail)) trail++;
        if (*trail != '\0') return NULL;
        return *arg ? arg : NULL;
    }
    char *end = arg;
    while (*end && !isspace((unsigned char)*end)) end++;
    char *trail = end;
    while (isspace((unsigned char)*trail)) trail++;
    if (*trail != '\0') return NULL;
    *end = '\0';
    return *arg ? arg : NULL;
}

typedef struct {
    const char *tag_pos;
    const char *tag_end;
    bool is_else;
} if_branch_entry;

typedef struct {
    if_branch_entry inline_buf[16];
    if_branch_entry *items;
    size_t count;
    size_t cap;
} if_branch_list;

static void if_branch_list_init(if_branch_list *list) {
    list->items = list->inline_buf;
    list->count = 0;
    list->cap = sizeof(list->inline_buf) / sizeof(list->inline_buf[0]);
}

static void if_branch_list_free(if_branch_list *list) {
    if (list->items && list->items != list->inline_buf) cwist_free(list->items);
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
}

static bool if_branch_list_push(if_branch_list *list, const char *tag_pos, const char *tag_end,
                                bool is_else) {
    if (list->count >= list->cap) {
        size_t new_cap = list->cap ? list->cap * 2 : 16;
        if (new_cap < list->cap || new_cap > SIZE_MAX / sizeof(if_branch_entry)) return false;
        if_branch_entry *grown;
        if (list->items == list->inline_buf) {
            grown = (if_branch_entry *)cwist_alloc(new_cap * sizeof(if_branch_entry));
            if (!grown) return false;
            memcpy(grown, list->inline_buf, list->count * sizeof(if_branch_entry));
        } else {
            grown = (if_branch_entry *)cwist_realloc(list->items,
                                                     new_cap * sizeof(if_branch_entry));
            if (!grown) return false;
        }
        list->items = grown;
        list->cap = new_cap;
    }
    list->items[list->count].tag_pos = tag_pos;
    list->items[list->count].tag_end = tag_end;
    list->items[list->count].is_else = is_else;
    list->count++;
    return true;
}

/**
 * @brief Find the delimiter that ends a tag, skipping quoted literals.
 *
 * Quotes count only where the tag's grammar reads a literal: filter arguments
 * of a variable, if/elif expressions, and include/extends paths. A literal has
 * to close within the longest tag the renderer accepts; otherwise its quote is
 * plain text, which also keeps the lookahead short.
 *
 * @param body  First character after the opening "{{" or "{%".
 * @param close '}' for a variable, '%' for a control tag.
 * @return Pointer to the closing delimiter, or NULL when there is none.
 */
static const char *find_tag_end(const char *body, char close) {
    const char delim[] = {close, '}', '\0'};
    const char *p = body;
    size_t max_len = TEMPLATE_MAX_VARIABLE;
    bool escapes = false;

    const char *plain_end = strstr(body, delim);
    if (!plain_end) return NULL;
    if (close == '}') {
        p = memchr(body, '|', (size_t)(plain_end - body));
        if (!p) return plain_end;
    } else {
        max_len = TEMPLATE_MAX_TAG;
        switch (tag_command(body)) {
            case TAG_IF:
            case TAG_ELIF: escapes = true; break;
            case TAG_INCLUDE:
            case TAG_EXTENDS:
                while (isspace((unsigned char)*p)) p++;
                p += strcspn(p, TAG_DELIMS "%}");
                while (isspace((unsigned char)*p)) p++;
                if (*p != '"' && *p != '\'') return plain_end;
                break;
            default: return plain_end;
        }
    }

    const char *limit = body + strnlen(body, max_len);
    while (p < limit) {
        if (p[0] == close && p[1] == '}') return p;
        if (*p == '"' || *p == '\'') {
            const char *q = p + 1;
            while (q < limit && *q != *p) q += (escapes && q[0] == '\\' && q[1]) ? 2 : 1;
            if (q >= limit) break;
            p = q;
        }
        p++;
    }
    return strstr(p, delim);
}

/** @brief Locate the matching {% endraw %} terminator after {% raw %}. */
static const char *find_raw_end(const char *start) {
    const char *scan = start;
    while (*scan) {
        const char *open = strstr(scan, "{%");
        if (!open) return NULL;
        const char *p = open + 2;
        while (*p && isspace((unsigned char)*p)) p++;
        if (strncmp(p, "endraw", 6) == 0) {
            const char *after = p + 6;
            while (*after && isspace((unsigned char)*after)) after++;
            if (after[0] == '%' && after[1] == '}') return open;
        }
        scan = open + 2;
    }
    return NULL;
}

typedef struct {
    template_tag_kind open_kind;
    const char *opening;
    bool seen_else;
} block_stack_frame;

typedef struct {
    block_stack_frame inline_buf[16];
    block_stack_frame *items;
    size_t count;
    size_t cap;
} block_stack;

static void block_stack_init(block_stack *stack) {
    stack->items = stack->inline_buf;
    stack->count = 0;
    stack->cap = sizeof(stack->inline_buf) / sizeof(stack->inline_buf[0]);
}

static void block_stack_free(block_stack *stack) {
    if (stack->items && stack->items != stack->inline_buf) cwist_free(stack->items);
    stack->items = NULL;
    stack->count = 0;
    stack->cap = 0;
}

static bool block_stack_push(block_stack *stack, template_tag_kind open_kind,
                             const char *opening) {
    if (stack->count >= stack->cap) {
        size_t new_cap = stack->cap ? stack->cap * 2 : 16;
        if (new_cap < stack->cap || new_cap > SIZE_MAX / sizeof(block_stack_frame)) return false;
        block_stack_frame *grown;
        if (stack->items == stack->inline_buf) {
            grown = (block_stack_frame *)cwist_alloc(new_cap * sizeof(block_stack_frame));
            if (!grown) return false;
            memcpy(grown, stack->inline_buf, stack->count * sizeof(block_stack_frame));
        } else {
            grown = (block_stack_frame *)cwist_realloc(stack->items,
                                                         new_cap * sizeof(block_stack_frame));
            if (!grown) return false;
        }
        stack->items = grown;
        stack->cap = new_cap;
    }
    stack->items[stack->count].open_kind = open_kind;
    stack->items[stack->count].opening = opening;
    stack->items[stack->count].seen_else = false;
    stack->count++;
    return true;
}

static template_tag_kind block_close_for_open(template_tag_kind open_kind) {
    switch (open_kind) {
        case TAG_IF: return TAG_ENDIF;
        case TAG_FOR: return TAG_ENDFOR;
        case TAG_BLOCK: return TAG_ENDBLOCK;
        default: return TAG_NONE;
    }
}

/** @brief Locate a matching control terminator without reading tags inside comments/variables/raw. */
static const char *find_block_end(const char *start, const char *opening,
                                  template_tag_kind open_kind, if_branch_list *branches,
                                  const template_source *source) {
    block_stack stack;
    block_stack_init(&stack);
    /* Initial push always fits inside stack.inline_buf. */
    (void)block_stack_push(&stack, open_kind, opening);
    const char *scan = start;
    const char *end;
    const char *err_pos = opening;
    cwist_template_error_code_t err_code = CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK;

    while (*scan) {
        if (scan[0] != '{') {
            scan++;
            continue;
        }
        switch (scan[1]) {
            case '#':
                end = strstr(scan + 2, "#}");
                if (!end) goto unclosed_block;
                scan = end + 2;
                break;
            case '{':
                end = find_tag_end(scan + 2, '}');
                if (!end) goto unclosed_tag;
                scan = end + 2;
                break;
            case '%': {
                end = find_tag_end(scan + 2, '%');
                if (!end) goto unclosed_tag;
                template_tag_kind kind = tag_command(scan + 2);
                if (kind == TAG_NONE) {
                    err_pos = scan;
                    err_code = CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT;
                    goto fail;
                }
                if (kind == TAG_RAW) {
                    const char *raw_end = find_raw_end(end + 2);
                    if (!raw_end) {
                        err_pos = scan;
                        err_code = CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK;
                        goto fail;
                    }
                    scan = strstr(raw_end, "%}") + 2;
                    break;
                }
                if (kind == TAG_ENDRAW) {
                    err_pos = scan;
                    err_code = CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK;
                    goto fail;
                }
                block_stack_frame *top = &stack.items[stack.count - 1];
                if (kind == TAG_IF || kind == TAG_FOR || kind == TAG_BLOCK) {
                    if (!block_stack_push(&stack, kind, scan)) {
                        err_pos = scan;
                        err_code = CWIST_TEMPLATE_ERROR_NO_MEMORY;
                        goto fail;
                    }
                } else if (kind == TAG_ENDIF || kind == TAG_ENDFOR || kind == TAG_ENDBLOCK) {
                    if (kind != block_close_for_open(top->open_kind)) {
                        err_pos = scan;
                        err_code = CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK;
                        goto fail;
                    }
                    stack.count--;
                    if (stack.count == 0) {
                        block_stack_free(&stack);
                        return scan;
                    }
                } else if (kind == TAG_ELIF || kind == TAG_ELSE) {
                    if (top->open_kind != TAG_IF || top->seen_else ||
                        (stack.count == 1 && !branches)) {
                        err_pos = scan;
                        err_code = CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK;
                        goto fail;
                    }
                    if (kind == TAG_ELSE) top->seen_else = true;
                    if (stack.count == 1 &&
                        !if_branch_list_push(branches, scan, end, kind == TAG_ELSE)) {
                        err_pos = scan;
                        err_code = CWIST_TEMPLATE_ERROR_NO_MEMORY;
                        goto fail;
                    }
                }
                scan = end + 2;
                break;
            }
            default: scan++; break;
        }
    }

unclosed_block:
    err_pos = stack.items[stack.count - 1].opening;
    err_code = CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK;
    goto fail;

unclosed_tag:
    err_pos = scan;
    err_code = CWIST_TEMPLATE_ERROR_UNCLOSED_TAG;
fail:
    block_stack_free(&stack);
    template_report_error(source, err_pos, err_code);
    return NULL;
}

/** @brief Truthiness used by {% if %}: non-empty strings/containers, non-zero numbers, true. */
static bool json_truthy(const cJSON *value) {
    if (!value) return false;
    switch (value->type & 0xFF) {
        case cJSON_True: return true;
        case cJSON_String: return value->valuestring && value->valuestring[0] != '\0';
        case cJSON_Object:
        case cJSON_Array: return cJSON_GetArraySize(value) > 0;
        case cJSON_Number: return value->valuedouble != 0;
        default: return false;
    }
}

/** @brief Text form of a scalar value for {{ }} output, or NULL when it prints nothing. */
static const char *json_scalar_text(const cJSON *value, char *buf, size_t buf_len) {
    switch (value->type & 0xFF) {
        case cJSON_String: return value->valuestring;
        case cJSON_Number: cwist_number_format_double(buf, buf_len, value->valuedouble); return buf;
        case cJSON_True: return "true";
        case cJSON_False: return "false";
        default: return NULL;
    }
}

/**
 * @brief Apply a simple filter and return a dynamically sized string.
 * Supported filters: upper, lower, escape, trim, length, default(arg).
 */
static bool template_append_len(cwist_sstring *output, const char *data, size_t len);
static bool template_append(cwist_sstring *output, const char *text);

static cwist_sstring *apply_filter(const char *value, const char *filter) {
    if (!filter) return NULL;
    cwist_sstring *out = cwist_sstring_create();
    if (!out) return NULL;

    if (strcmp(filter, "upper") == 0 || strcmp(filter, "lower") == 0) {
        bool upper = strcmp(filter, "upper") == 0;
        if (value) {
            const char *p = value;
            size_t rem = strlen(value);
            while (rem > 0) {
                char chunk[256];
                size_t len = rem < sizeof(chunk) ? rem : sizeof(chunk);
                for (size_t i = 0; i < len; i++) {
                    unsigned char c = (unsigned char)p[i];
                    chunk[i] = (char)(upper ? toupper(c) : tolower(c));
                }
                if (!template_append_len(out, chunk, len)) goto oom;
                p += len;
                rem -= len;
            }
        }
    } else if (strcmp(filter, "escape") == 0 || strcmp(filter, "e") == 0) {
        cwist_error_t err = cwist_sstring_append_escaped(out, value);
        bool ok = cwist_error_is_ok(&err);
        cwist_error_dispose(&err);
        if (!ok) goto oom;
    } else if (strcmp(filter, "trim") == 0) {
        if (value && *value) {
            const char *s = value;
            while (isspace((unsigned char)*s)) s++;
            size_t vlen = strlen(value);
            const char *e = value + vlen - 1;
            while (e > s && isspace((unsigned char)*e)) e--;
            if (s <= e && !template_append_len(out, s, (size_t)(e - s + 1))) goto oom;
        }
    } else if (strcmp(filter, "length") == 0 || strcmp(filter, "len") == 0) {
        /* Code points, not bytes: UTF-8 continuation bytes are not counted
         * (#986). Arrays and objects are counted in apply_filters(). */
        size_t count = 0;
        for (const unsigned char *c = (const unsigned char *)(value ? value : ""); *c; c++)
            if ((*c & 0xC0) != 0x80) count++;
        char length[64];
        snprintf(length, sizeof(length), "%zu", count);
        if (!template_append(out, length)) goto oom;
    } else if (value && !template_append(out, value)) {
        goto oom;
    }
    return out;

oom:
    cwist_sstring_destroy(out);
    return NULL;
}

/**
 * @brief Split the next filter off a chain at a '|' outside quotes.
 * @return The filter (trimmed, NUL-terminated in place), or NULL at the end.
 */
static char *next_filter(char **cursor) {
    char *p = *cursor;
    if (!p) return NULL;
    while (isspace((unsigned char)*p) || *p == '|') p++;
    if (!*p) {
        *cursor = NULL;
        return NULL;
    }
    char *start = p;
    char quote = 0;
    for (; *p; p++) {
        if (quote) {
            if (*p == quote) quote = 0;
        } else if (*p == '"' || *p == '\'') {
            quote = *p;
        } else if (*p == '|') {
            break;
        }
    }
    *cursor = *p ? p + 1 : NULL;
    *p = '\0';
    char *end = p;
    while (end > start && isspace((unsigned char)end[-1])) *--end = '\0';
    return start;
}

/**
 * @brief Argument of default(...): a quoted string literal (quotes removed)
 *        or, for compatibility, the bare text between the parentheses.
 * @return true when @p filter is a well-formed default(...) call.
 */
static bool default_argument(const char *filter, const char **arg, size_t *arg_len) {
    if (strncmp(filter, "default", 7) != 0) return false;
    const char *lp = filter + 7;
    while (isspace((unsigned char)*lp)) lp++;
    if (*lp != '(') return false;
    const char *rp = strrchr(lp, ')');
    if (!rp) return false;
    const char *s = lp + 1;
    const char *e = rp;
    while (s < e && isspace((unsigned char)*s)) s++;
    while (e > s && isspace((unsigned char)e[-1])) e--;
    if (e - s >= 2 && (*s == '"' || *s == '\'') && e[-1] == *s) {
        s++;
        e--;
    }
    *arg = s;
    *arg_len = (size_t)(e - s);
    return true;
}

/**
 * @brief Apply a filter chain to a variable.
 * @param value Scalar text of the variable, or NULL when it is missing, null,
 *              an array or an object.
 * @param node  The variable's JSON node (NULL when missing); lets length
 *              count array and object members.
 * @param filters Filter chain after the first '|' (modified in place), or NULL.
 * @param oom Set to true when rendering fails because storage cannot be allocated.
 * @return Rendered text, or NULL when there is nothing to print or allocation fails.
 */
static cwist_sstring *apply_filters_impl(const char *value, const cJSON *node, char *filters,
                                         bool default_autoescape, bool *oom) {
    *oom = false;
    bool have = value != NULL;
    cwist_sstring *current = cwist_sstring_create();
    if (!current) {
        *oom = true;
        return NULL;
    }
    if (!template_append(current, value ? value : "")) {
        cwist_sstring_destroy(current);
        goto oom;
    }

    bool autoescape = default_autoescape;
    bool escaped = false;
    char *cursor = filters;
    char *filter;
    while ((filter = next_filter(&cursor)) != NULL) {
        const char *arg = NULL;
        size_t arg_len = 0;
        if (strcmp(filter, "safe") == 0 || strcmp(filter, "raw") == 0) {
            autoescape = false;
        } else if (default_argument(filter, &arg, &arg_len)) {
            /* Applies to a missing variable as well as an empty one (#985). An
             * array or object with members has no text but is neither (#1979). */
            bool has_members = !have && cJSON_GetArraySize(node) > 0;
            if (!has_members && (!have || !current->data || !current->data[0])) {
                cwist_sstring_destroy(current);
                current = cwist_sstring_create();
                if (!current) goto oom;
                if (!template_append(current, "") || !template_append_len(current, arg, arg_len)) {
                    cwist_sstring_destroy(current);
                    goto oom;
                }
                have = true;
                escaped = false;
            }
        } else if (!have && (strcmp(filter, "length") == 0 || strcmp(filter, "len") == 0)) {
            /* Item count for arrays and objects, 0 for a missing value (#986).
             * No earlier filter has produced text, so node is still the value. */
            char length[64];
            snprintf(length, sizeof(length), "%d", node ? cJSON_GetArraySize(node) : 0);
            cwist_sstring_destroy(current);
            current = cwist_sstring_create();
            if (!current) goto oom;
            if (!template_append(current, length)) {
                cwist_sstring_destroy(current);
                goto oom;
            }
            have = true;
        } else if (have) {
            cwist_sstring *next = apply_filter(current->data, filter);
            if (!next) {
                cwist_sstring_destroy(current);
                goto oom;
            }
            cwist_sstring_destroy(current);
            current = next;
            /* Sticky: once escaped, later filters (upper, trim, ...) work
             * on markup, and escaping it again would print "&amp;lt;". */
            if (strcmp(filter, "escape") == 0 || strcmp(filter, "e") == 0) escaped = true;
        }
    }
    if (!have) {
        cwist_sstring_destroy(current);
        return NULL;
    }
    if (autoescape && !escaped) {
        cwist_sstring *next = cwist_sstring_create();
        if (!next) {
            cwist_sstring_destroy(current);
            goto oom;
        }
        cwist_error_t err = cwist_sstring_append_escaped(next, current->data);
        bool ok = cwist_error_is_ok(&err);
        cwist_error_dispose(&err);
        cwist_sstring_destroy(current);
        if (!ok) {
            cwist_sstring_destroy(next);
            goto oom;
        }
        current = next;
    }
    return current;

oom:
    *oom = true;
    return NULL;
}

static cwist_sstring *apply_filters(const char *value, const cJSON *node, char *filters,
                                    bool *oom) {
    return apply_filters_impl(value, node, filters, true, oom);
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
            if (s->name && strcmp(s->name, token) == 0) {
                current = s->value;
                found_in_scope = true;
                break;
            }
        }
        if (!found_in_scope) {
            current = cJSON_IsObject(context) ? cJSON_GetObjectItemCaseSensitive(context, token)
                                              : NULL;
        }
        while (current && (token = strtok_r(NULL, ".", &saveptr)) != NULL) {
            if (!cJSON_IsObject(current)) {
                current = NULL;
                break;
            }
            current = cJSON_GetObjectItemCaseSensitive(current, token);
        }
    }

    cwist_free(ptr_to_free);
    return current;
}

/* -------------------------------------------------------------------------
 * Expression evaluator for {% if <expr> %} and {% elif <expr> %}
 * Supports: ==, !=, <, <=, >, >=, and, or, not, parentheses, string/number/bool
 * literals, and dotted context/scope variable paths.
 * ---------------------------------------------------------------------- */

typedef enum {
    TVAL_NULL,
    TVAL_BOOL,
    TVAL_NUM,
    TVAL_STR,
    TVAL_JSON
} tmpl_val_kind;

typedef struct {
    tmpl_val_kind kind;
    bool bval;
    double nval;
    const char *sval;
    size_t slen;
    char *owned_str;
    const cJSON *jval;
} tmpl_val;

typedef enum {
    TCMP_NONE,
    TCMP_EQ,
    TCMP_NE,
    TCMP_LT,
    TCMP_LE,
    TCMP_GT,
    TCMP_GE
} tmpl_cmp_op;

typedef struct {
    const char *p;
    const cJSON *context;
    const template_scope *scope;
    bool error;
    bool oom;
    int expr_depth;
} tmpl_expr_parser;

static void tmpl_val_free(tmpl_val *v) {
    if (v && v->owned_str) {
        cwist_free(v->owned_str);
        v->owned_str = NULL;
    }
}

static tmpl_val tmpl_val_null(void) {
    tmpl_val v;
    memset(&v, 0, sizeof(v));
    v.kind = TVAL_NULL;
    return v;
}

static tmpl_val tmpl_val_bool(bool b) {
    tmpl_val v = tmpl_val_null();
    v.kind = TVAL_BOOL;
    v.bval = b;
    return v;
}

static tmpl_val tmpl_val_from_json(const cJSON *j) {
    tmpl_val v = tmpl_val_null();
    if (!j) return v;
    switch (j->type & 0xFF) {
        case cJSON_True:
            v.kind = TVAL_BOOL;
            v.bval = true;
            break;
        case cJSON_False:
            v.kind = TVAL_BOOL;
            v.bval = false;
            break;
        case cJSON_Number:
            v.kind = TVAL_NUM;
            v.nval = j->valuedouble;
            break;
        case cJSON_String:
            v.kind = TVAL_STR;
            v.sval = j->valuestring ? j->valuestring : "";
            v.slen = strlen(v.sval);
            break;
        case cJSON_Array:
        case cJSON_Object:
            v.kind = TVAL_JSON;
            v.jval = j;
            break;
        default: v.kind = TVAL_NULL; break;
    }
    return v;
}

static bool tmpl_val_truthy(const tmpl_val *v) {
    if (!v) return false;
    switch (v->kind) {
        case TVAL_NULL: return false;
        case TVAL_BOOL: return v->bval;
        case TVAL_NUM: return v->nval != 0.0;
        case TVAL_STR: return v->sval && v->slen > 0;
        case TVAL_JSON: return json_truthy(v->jval);
        default: return false;
    }
}

static bool tmpl_val_equal(const tmpl_val *a, const tmpl_val *b) {
    if (a->kind != b->kind) return false;
    switch (a->kind) {
        case TVAL_NULL: return true;
        case TVAL_BOOL: return a->bval == b->bval;
        case TVAL_NUM: return a->nval == b->nval;
        case TVAL_STR: return a->slen == b->slen && memcmp(a->sval, b->sval, a->slen) == 0;
        case TVAL_JSON: return a->jval && b->jval && cJSON_Compare(a->jval, b->jval, true);
        default: return false;
    }
}

static bool tmpl_val_compare(const tmpl_val *a, const tmpl_val *b, tmpl_cmp_op op) {
    if (op == TCMP_EQ) return tmpl_val_equal(a, b);
    if (op == TCMP_NE) return !tmpl_val_equal(a, b);
    if (a->kind != b->kind) return false;
    int cmp = 0;
    if (a->kind == TVAL_NUM) {
        if (a->nval < b->nval)
            cmp = -1;
        else if (a->nval > b->nval)
            cmp = 1;
        else
            cmp = 0;
    } else if (a->kind == TVAL_STR) {
        size_t min_len = a->slen < b->slen ? a->slen : b->slen;
        cmp = min_len ? memcmp(a->sval, b->sval, min_len) : 0;
        if (cmp == 0) cmp = (a->slen < b->slen) ? -1 : (a->slen > b->slen ? 1 : 0);
    } else if (a->kind == TVAL_BOOL) {
        cmp = (int)a->bval - (int)b->bval;
    } else {
        return false;
    }
    switch (op) {
        case TCMP_LT: return cmp < 0;
        case TCMP_LE: return cmp <= 0;
        case TCMP_GT: return cmp > 0;
        case TCMP_GE: return cmp >= 0;
        default: return false;
    }
}

static void expr_skip_ws(tmpl_expr_parser *ep) {
    while (*ep->p && isspace((unsigned char)*ep->p)) ep->p++;
}

static bool expr_is_ident_stop(char c) {
    return c == '\0' || isspace((unsigned char)c) || c == '=' || c == '!' || c == '<' ||
           c == '>' || c == '(' || c == ')' || c == '"' || c == '\'';
}

static bool expr_match_kw(tmpl_expr_parser *ep, const char *kw) {
    expr_skip_ws(ep);
    size_t len = strlen(kw);
    if (strncmp(ep->p, kw, len) == 0 && expr_is_ident_stop(ep->p[len])) {
        ep->p += len;
        return true;
    }
    return false;
}

static tmpl_val expr_parse_or(tmpl_expr_parser *ep);

static tmpl_val expr_parse_primary(tmpl_expr_parser *ep) {
    expr_skip_ws(ep);
    if (ep->error || ep->oom) return tmpl_val_null();
    if (ep->expr_depth >= CWIST_TEMPLATE_MAX_DEPTH) {
        ep->error = true;
        return tmpl_val_null();
    }

    if (*ep->p == '(') {
        ep->p++;
        ep->expr_depth++;
        tmpl_val inner = expr_parse_or(ep);
        ep->expr_depth--;
        expr_skip_ws(ep);
        if (*ep->p != ')') {
            tmpl_val_free(&inner);
            ep->error = true;
            return tmpl_val_null();
        }
        ep->p++;
        return inner;
    }

    if (*ep->p == '"' || *ep->p == '\'') {
        char quote = *ep->p++;
        const char *start = ep->p;
        bool has_escape = false;
        while (*ep->p && *ep->p != quote) {
            if (*ep->p == '\\' && ep->p[1] != '\0') {
                has_escape = true;
                ep->p += 2;
            } else {
                ep->p++;
            }
        }
        if (*ep->p != quote) {
            ep->error = true;
            return tmpl_val_null();
        }
        const char *end = ep->p;
        ep->p++; /* consume closing quote */
        tmpl_val v = tmpl_val_null();
        v.kind = TVAL_STR;
        if (!has_escape) {
            v.sval = start;
            v.slen = (size_t)(end - start);
            return v;
        }
        size_t raw_len = (size_t)(end - start);
        char *buf = (char *)cwist_alloc(raw_len + 1);
        if (!buf) {
            ep->oom = true;
            return tmpl_val_null();
        }
        size_t out_len = 0;
        for (const char *s = start; s < end; s++) {
            if (*s == '\\' && s + 1 < end) {
                s++;
                switch (*s) {
                    case 'n': buf[out_len++] = '\n'; break;
                    case 'r': buf[out_len++] = '\r'; break;
                    case 't': buf[out_len++] = '\t'; break;
                    default: buf[out_len++] = *s; break;
                }
            } else {
                buf[out_len++] = *s;
            }
        }
        buf[out_len] = '\0';
        v.sval = buf;
        v.slen = out_len;
        v.owned_str = buf;
        return v;
    }

    if (isdigit((unsigned char)*ep->p) || (*ep->p == '-' && isdigit((unsigned char)ep->p[1]))) {
        char *end = NULL;
        double num = strtod(ep->p, &end);
        if (!end || end == ep->p || !expr_is_ident_stop(*end)) {
            ep->error = true;
            return tmpl_val_null();
        }
        ep->p = end;
        tmpl_val v = tmpl_val_null();
        v.kind = TVAL_NUM;
        v.nval = num;
        return v;
    }

    if (expr_match_kw(ep, "true")) return tmpl_val_bool(true);
    if (expr_match_kw(ep, "false")) return tmpl_val_bool(false);
    if (expr_match_kw(ep, "null")) return tmpl_val_null();
    if (expr_match_kw(ep, "and") || expr_match_kw(ep, "or")) {
        ep->error = true;
        return tmpl_val_null();
    }

    const char *start = ep->p;
    while (!expr_is_ident_stop(*ep->p)) ep->p++;
    size_t len = (size_t)(ep->p - start);
    if (len == 0) {
        ep->error = true;
        return tmpl_val_null();
    }

    char stack_ident[256];
    char *ident = stack_ident;
    if (len >= sizeof(stack_ident)) {
        ident = cwist_strndup(start, len);
        if (!ident) {
            ep->oom = true;
            return tmpl_val_null();
        }
    } else {
        memcpy(stack_ident, start, len);
        stack_ident[len] = '\0';
    }
    const cJSON *node = get_value_from_context(ep->context, ep->scope, ident);
    if (ident != stack_ident) cwist_free(ident);
    return tmpl_val_from_json(node);
}

static tmpl_val expr_parse_comparison(tmpl_expr_parser *ep) {
    tmpl_val lhs = expr_parse_primary(ep);
    if (ep->error || ep->oom) {
        tmpl_val_free(&lhs);
        return tmpl_val_null();
    }
    expr_skip_ws(ep);
    tmpl_cmp_op op = TCMP_NONE;
    if (ep->p[0] == '=' && ep->p[1] == '=') {
        op = TCMP_EQ;
        ep->p += 2;
    } else if (ep->p[0] == '!' && ep->p[1] == '=') {
        op = TCMP_NE;
        ep->p += 2;
    } else if (ep->p[0] == '<' && ep->p[1] == '=') {
        op = TCMP_LE;
        ep->p += 2;
    } else if (ep->p[0] == '>' && ep->p[1] == '=') {
        op = TCMP_GE;
        ep->p += 2;
    } else if (ep->p[0] == '<') {
        op = TCMP_LT;
        ep->p += 1;
    } else if (ep->p[0] == '>') {
        op = TCMP_GT;
        ep->p += 1;
    }
    if (op == TCMP_NONE) return lhs;

    tmpl_val rhs = expr_parse_primary(ep);
    if (ep->error || ep->oom) {
        tmpl_val_free(&lhs);
        tmpl_val_free(&rhs);
        return tmpl_val_null();
    }
    bool res = tmpl_val_compare(&lhs, &rhs, op);
    tmpl_val_free(&lhs);
    tmpl_val_free(&rhs);
    return tmpl_val_bool(res);
}

static tmpl_val expr_parse_not(tmpl_expr_parser *ep) {
    if (expr_match_kw(ep, "not")) {
        if (ep->expr_depth >= CWIST_TEMPLATE_MAX_DEPTH) {
            ep->error = true;
            return tmpl_val_null();
        }
        ep->expr_depth++;
        tmpl_val operand = expr_parse_not(ep);
        ep->expr_depth--;
        if (ep->error || ep->oom) {
            tmpl_val_free(&operand);
            return tmpl_val_null();
        }
        bool res = !tmpl_val_truthy(&operand);
        tmpl_val_free(&operand);
        return tmpl_val_bool(res);
    }
    return expr_parse_comparison(ep);
}

static tmpl_val expr_parse_and(tmpl_expr_parser *ep) {
    tmpl_val lhs = expr_parse_not(ep);
    while (!ep->error && !ep->oom && expr_match_kw(ep, "and")) {
        tmpl_val rhs = expr_parse_not(ep);
        bool res = tmpl_val_truthy(&lhs) && tmpl_val_truthy(&rhs);
        tmpl_val_free(&lhs);
        tmpl_val_free(&rhs);
        lhs = tmpl_val_bool(res);
    }
    return lhs;
}

static tmpl_val expr_parse_or(tmpl_expr_parser *ep) {
    tmpl_val lhs = expr_parse_and(ep);
    while (!ep->error && !ep->oom && expr_match_kw(ep, "or")) {
        tmpl_val rhs = expr_parse_and(ep);
        bool res = tmpl_val_truthy(&lhs) || tmpl_val_truthy(&rhs);
        tmpl_val_free(&lhs);
        tmpl_val_free(&rhs);
        lhs = tmpl_val_bool(res);
    }
    return lhs;
}

static bool eval_if_expr(const char *expr, const cJSON *context, const template_scope *scope,
                         bool *out_result, bool *out_oom) {
    *out_result = false;
    *out_oom = false;
    if (!expr) return false;
    tmpl_expr_parser ep = {
        .p = expr,
        .context = context,
        .scope = scope,
        .error = false,
        .oom = false,
        .expr_depth = 0,
    };
    tmpl_val v = expr_parse_or(&ep);
    expr_skip_ws(&ep);
    if (*ep.p != '\0') ep.error = true;
    if (ep.error || ep.oom) {
        tmpl_val_free(&v);
        *out_oom = ep.oom;
        return false;
    }
    *out_result = tmpl_val_truthy(&v);
    tmpl_val_free(&v);
    return true;
}

static const template_block_entry *find_block_override(const template_block_entry *blocks,
                                                       const char *name) {
    for (const template_block_entry *b = blocks; b; b = b->next) {
        if (strcmp(b->name, name) == 0) return b;
    }
    return NULL;
}

static bool block_entry_same_origin(const template_source *source,
                                    const template_block_entry *entry, const char *body_pos) {
    if (!source || !entry || !source->text) return false;
    bool same_file = (source->file_path == entry->file_path) ||
                     (source->file_path && entry->file_path &&
                      strcmp(source->file_path, entry->file_path) == 0);
    return same_file &&
           entry->content_offset == source->text_offset + (size_t)(body_pos - source->text);
}

static const template_block_entry *find_next_block_override(const template_block_entry *blocks,
                                                            const char *name,
                                                            const template_source *base_source,
                                                            const char *base_body) {
    for (const template_block_entry *b = find_block_override(blocks, name); b;
         b = find_block_override(b->next, name)) {
        if (!block_entry_same_origin(base_source, b, base_body)) return b;
    }
    return NULL;
}

static void free_block_list(template_block_entry *head) {
    while (head) {
        template_block_entry *next = head->next;
        cwist_free(head->name);
        cwist_free(head->content);
        cwist_free(head->file_path);
        cwist_free(head->base_dir);
        cwist_free(head);
        head = next;
    }
}

static bool budget_consume_block_bytes(const template_source *source, const char *position,
                                       size_t len) {
    if (!source || !source->budget) return true;
    if (source->budget->block_bytes > source->budget->max_block_bytes ||
        len > source->budget->max_block_bytes - source->budget->block_bytes) {
        template_report_error(source, position, CWIST_TEMPLATE_ERROR_NO_MEMORY);
        return false;
    }
    source->budget->block_bytes += len;
    return true;
}

static bool extract_child_blocks_depth(const char *template_str, const template_source *source,
                                       template_block_entry **out, int depth) {
    template_block_entry *head = NULL;
    const char *p = template_str;
    *out = NULL;
    if (depth > CWIST_TEMPLATE_MAX_DEPTH) {
        template_report_error(source, p, CWIST_TEMPLATE_ERROR_DEPTH);
        return false;
    }
    while (*p) {
        if (p[0] != '{') {
            p++;
            continue;
        }
        if (p[1] == '#') {
            const char *end = strstr(p + 2, "#}");
            if (!end) {
                template_report_error(source, p, CWIST_TEMPLATE_ERROR_UNCLOSED_TAG);
                goto fail;
            }
            p = end + 2;
            continue;
        }
        if (p[1] == '{') {
            const char *end = find_tag_end(p + 2, '}');
            if (!end) {
                template_report_error(source, p, CWIST_TEMPLATE_ERROR_UNCLOSED_TAG);
                goto fail;
            }
            p = end + 2;
            continue;
        }
        if (p[1] == '%') {
            const char *opening = p;
            const char *tag_end = find_tag_end(p + 2, '%');
            if (!tag_end) {
                template_report_error(source, opening, CWIST_TEMPLATE_ERROR_UNCLOSED_TAG);
                goto fail;
            }
            char tag[TEMPLATE_MAX_TAG] = {0};
            size_t tag_len = (size_t)(tag_end - (p + 2));
            if (tag_len >= sizeof(tag)) {
                template_report_error(source, opening, CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
                goto fail;
            }
            memcpy(tag, p + 2, tag_len);
            p = tag_end + 2;

            char *tag_saveptr = NULL;
            char *cmd = strtok_r(tag, TAG_DELIMS, &tag_saveptr);
            template_tag_kind ckind = cmd ? classify_command(cmd, strlen(cmd)) : TAG_NONE;
            if (ckind == TAG_RAW) {
                const char *raw_end = find_raw_end(p);
                if (!raw_end) {
                    template_report_error(source, opening, CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK);
                    goto fail;
                }
                p = strstr(raw_end, "%}") + 2;
            } else if (ckind == TAG_BLOCK) {
                char *bname = strtok_r(NULL, TAG_DELIMS, &tag_saveptr);
                if (bname) {
                    const char *block_body_start = p;
                    const char *block_end = find_block_end(p, opening, TAG_BLOCK, NULL, source);
                    if (!block_end) goto fail;
                    size_t blen = (size_t)(block_end - block_body_start);
                    if (blen == SIZE_MAX ||
                        !budget_consume_block_bytes(source, opening, blen + 1)) {
                        goto fail;
                    }
                    template_block_entry *entry =
                        (template_block_entry *)cwist_alloc(sizeof(*entry));
                    if (!entry) goto nomem;
                    memset(entry, 0, sizeof(*entry));
                    entry->name = cwist_strdup(bname);
                    entry->content = (char *)cwist_alloc(blen + 1);
                    entry->file_path = source->file_path ? cwist_strdup(source->file_path) : NULL;
                    entry->base_dir = source->base_dir ? cwist_strdup(source->base_dir) : NULL;
                    entry->content_offset =
                        source->text
                            ? source->text_offset + (size_t)(block_body_start - source->text)
                            : 0;
                    if (!entry->name || !entry->content ||
                        (source->file_path && !entry->file_path) ||
                        (source->base_dir && !entry->base_dir)) {
                        cwist_free(entry->name);
                        cwist_free(entry->content);
                        cwist_free(entry->file_path);
                        cwist_free(entry->base_dir);
                        cwist_free(entry);
                        goto nomem;
                    }
                    memcpy(entry->content, block_body_start, blen);
                    entry->content[blen] = '\0';
                    entry->next = head;
                    head = entry;

                    /* Also extract nested {% block %} overrides inside this block (#1896). */
                    template_source nested_source = *source;
                    nested_source.text = entry->content;
                    nested_source.text_offset = entry->content_offset;
                    template_block_entry *nested = NULL;
                    if (!extract_child_blocks_depth(entry->content, &nested_source, &nested,
                                                    depth + 1)) {
                        goto fail;
                    }
                    if (nested) {
                        template_block_entry *ntail = nested;
                        while (ntail->next) ntail = ntail->next;
                        ntail->next = head;
                        head = nested;
                    }

                    p = strstr(block_end, "%}") + 2;
                }
            }
        } else {
            p++;
        }
    }
    *out = head;
    return true;

nomem:
    template_report_error(source, p, CWIST_TEMPLATE_ERROR_NO_MEMORY);
fail:
    free_block_list(head);
    return false;
}

static bool extract_child_blocks(const char *template_str, const template_source *source,
                                 template_block_entry **out) {
    return extract_child_blocks_depth(template_str, source, out, 0);
}

static bool budget_consume_step(const template_source *source, const char *position) {
    if (!source || !source->budget) return true;
    if (source->budget->remaining_steps == 0) {
        template_report_error(source, position, CWIST_TEMPLATE_ERROR_DEPTH);
        return false;
    }
    source->budget->remaining_steps--;
    return true;
}

static bool budget_consume_bytes(const template_source *source, const char *position, size_t len) {
    if (!source || !source->budget) return true;
    if (source->budget->output_bytes > source->budget->max_output_bytes ||
        len > source->budget->max_output_bytes - source->budget->output_bytes) {
        template_report_error(source, position, CWIST_TEMPLATE_ERROR_NO_MEMORY);
        return false;
    }
    source->budget->output_bytes += len;
    return true;
}

static bool template_append_len(cwist_sstring *output, const char *data, size_t len) {
    cwist_error_t err = cwist_sstring_append_len(output, data, len);
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    return ok;
}

static bool template_append(cwist_sstring *output, const char *text) {
    cwist_error_t err = cwist_sstring_append(output, text);
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    return ok;
}

static bool template_append_budget_len(cwist_sstring *output, const char *data, size_t len,
                                       const template_source *source, const char *position) {
    if (!budget_consume_bytes(source, position, len)) return false;
    if (!template_append_len(output, data, len)) {
        template_report_error(source, position, CWIST_TEMPLATE_ERROR_NO_MEMORY);
        return false;
    }
    return true;
}

/** @brief Render @p block one level deeper and append it to @p output. */
static bool append_block(cwist_sstring *output, const char *block, const cJSON *context,
                         const template_scope *scope, int depth, const template_source *source,
                         template_tag_kind expected_end, bool allow_else) {
    if (!budget_consume_step(source, block)) return false;
    template_source block_source = *source;
    block_source.extends_allowed = false;
    block_source.expected_end = expected_end;
    block_source.allow_else = allow_else;
    cwist_sstring *rendered = render_internal(&block, context, scope, depth, &block_source);
    if (!rendered) return false;
    bool ok = template_append_len(output, rendered->data ? rendered->data : "", rendered->size);
    cwist_sstring_destroy(rendered);
    if (!ok) template_report_error(source, block, CWIST_TEMPLATE_ERROR_NO_MEMORY);
    return ok;
}

/**
 * @brief Recursively render a template string until the current control block ends.
 * @param template_str Cursor into the template source; advanced as tags are consumed.
 * @param context JSON context used for variable lookups and loop bindings.
 * @return Newly allocated rendered string fragment, or NULL on invalid input.
 */
static cwist_sstring *render_internal(const char **template_str, const cJSON *context,
                                      const template_scope *scope, int depth,
                                      const template_source *source) {
    if (!template_str || !*template_str) {
        template_report_error(source, NULL, CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
        return NULL;
    }

    cwist_sstring *output = cwist_sstring_create();
    /* Start from "" so an empty render still returns a NUL-terminated
     * buffer instead of data == NULL (#984). */
    if (output) {
        cwist_error_t init_err = cwist_sstring_assign(output, "");
        bool init_ok = cwist_error_is_ok(&init_err);
        cwist_error_dispose(&init_err);
        if (!init_ok || !output->data) {
            cwist_sstring_destroy(output);
            output = NULL;
        }
    }
    if (!output) {
        template_report_error(source, *template_str, CWIST_TEMPLATE_ERROR_NO_MEMORY);
        return NULL;
    }
    const char *p = *template_str;
    const char *start = p;

    /* Check for {% extends "parent.html" %} at the start of a template file. */
    if (source->extends_allowed) {
        const char *scan = p;
        while (isspace((unsigned char)*scan)) scan++;
        if (scan[0] == '{' && scan[1] == '%') {
            const char *tag_end = find_tag_end(scan + 2, '%');
            if (tag_end) {
                char first_tag[TEMPLATE_MAX_TAG] = {0};
                size_t ftlen = (size_t)(tag_end - (scan + 2));
                if (ftlen >= sizeof(first_tag)) {
                    template_report_error(source, scan, CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
                    cwist_sstring_destroy(output);
                    return NULL;
                }
                memcpy(first_tag, scan + 2, ftlen);
                char *sp = NULL;
                char *cmd = strtok_r(first_tag, TAG_DELIMS, &sp);
                if (cmd && classify_command(cmd, strlen(cmd)) == TAG_EXTENDS) {
                    char *parent_path = extract_tag_path(sp);
                    if (!parent_path) {
                        template_report_error(source, scan, CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
                        cwist_sstring_destroy(output);
                        return NULL;
                    }
                    {
                        if (!budget_consume_step(source, scan)) {
                            cwist_sstring_destroy(output);
                            return NULL;
                        }
                        char *resolved = (char *)cwist_alloc(PATH_MAX);
                        if (!resolved) {
                            template_report_error(source, scan, CWIST_TEMPLATE_ERROR_NO_MEMORY);
                            cwist_sstring_destroy(output);
                            return NULL;
                        }
                        if (!resolve_include_path(source->base_dir, parent_path, resolved,
                                                  PATH_MAX)) {
                            cwist_free(resolved);
                            template_report_error(source, scan,
                                                  CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
                            cwist_sstring_destroy(output);
                            return NULL;
                        }

                        template_block_entry *child_blocks = NULL;
                        if (!extract_child_blocks(tag_end + 2, source, &child_blocks)) {
                            cwist_free(resolved);
                            cwist_sstring_destroy(output);
                            return NULL;
                        }
                        template_block_entry *inherited_tail =
                            (template_block_entry *)source->blocks;
                        while (inherited_tail && inherited_tail->next)
                            inherited_tail = inherited_tail->next;
                        template_source parent_source = *source;
                        parent_source.blocks = source->blocks ? source->blocks : child_blocks;
                        parent_source.extends_allowed = true;
                        parent_source.expected_end = TAG_NONE;
                        parent_source.allow_else = false;
                        if (inherited_tail) inherited_tail->next = child_blocks;

                        cwist_sstring *res = render_file_internal(resolved, context, scope,
                                                                  depth + 1, &parent_source, scan,
                                                                  true);
                        cwist_free(resolved);
                        if (inherited_tail) inherited_tail->next = NULL;
                        free_block_list(child_blocks);
                        cwist_sstring_destroy(output);
                        if (!res) return NULL;
                        *template_str = p + strlen(p);
                        return res;
                    }
                }
            }
        }
    }

    while (*p) {
        if (p[0] != '{') {
            p++;
            continue;
        }
        const char *opening = p;

        switch (p[1]) {
            case '#': /* Comment: {# ... #} -- skip silently. */
                if (!template_append_budget_len(output, start, (size_t)(p - start), source, p))
                    goto fail;
                p += 2;
                while (*p && !(p[0] == '#' && p[1] == '}')) p++;
                if (!*p) {
                    template_report_error(source, opening, CWIST_TEMPLATE_ERROR_UNCLOSED_TAG);
                    goto fail;
                }
                p += 2;
                start = p;
                break;

            case '{': { /* Variable: {{ key [| filter] }} */
                if (!template_append_budget_len(output, start, (size_t)(p - start), source, p))
                    goto fail;
                p += 2;
                const char *var_start = p;
                p = find_tag_end(p, '}');
                if (!p) {
                    template_report_error(source, opening, CWIST_TEMPLATE_ERROR_UNCLOSED_TAG);
                    goto fail;
                }

                char var_buf[TEMPLATE_MAX_VARIABLE] = {0};
                size_t var_len = (size_t)(p - var_start);
                if (var_len >= sizeof(var_buf)) {
                    template_report_error(source, opening, CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
                    goto fail;
                }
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

                if (source->super_ctx && strcmp(trimmed_var, "block.super") == 0) {
                    if (depth >= CWIST_TEMPLATE_MAX_DEPTH) {
                        template_report_error(source, opening, CWIST_TEMPLATE_ERROR_DEPTH);
                        goto fail;
                    }
                    if (!budget_consume_step(source, opening)) goto fail;
                    const template_super_ctx *sc = source->super_ctx;
                    cwist_sstring *super_rendered = NULL;
                    if (sc->next_override && sc->next_override->content) {
                        const template_super_ctx next_sc = {
                            .block_name = sc->block_name,
                            .next_override = find_next_block_override(
                                sc->next_override->next, sc->block_name, sc->base_source,
                                sc->base_body),
                            .base_body = sc->base_body,
                            .base_source = sc->base_source,
                            .parent = sc->parent,
                        };
                        template_source super_source = *sc->base_source;
                        super_source.text = sc->next_override->content;
                        super_source.text_offset = sc->next_override->content_offset;
                        super_source.file_path = sc->next_override->file_path;
                        super_source.base_dir = sc->next_override->base_dir;
                        super_source.extends_allowed = false;
                        super_source.expected_end = TAG_NONE;
                        super_source.allow_else = false;
                        super_source.super_ctx = &next_sc;
                        const char *sp = sc->next_override->content;
                        super_rendered =
                            render_internal(&sp, context, scope, depth + 1, &super_source);
                    } else if (sc->base_body && sc->base_source) {
                        template_source super_source = *sc->base_source;
                        super_source.extends_allowed = false;
                        super_source.expected_end = TAG_ENDBLOCK;
                        super_source.allow_else = false;
                        /* Base body has no further parent for this block; do not leak
                         * an enclosing outer block's super_ctx into it. */
                        super_source.super_ctx = NULL;
                        const char *sp = sc->base_body;
                        super_rendered =
                            render_internal(&sp, context, scope, depth + 1, &super_source);
                    }
                    if (!super_rendered) goto fail;
                    if (filter) {
                        /* Parent block HTML is already rendered and autoescaped;
                         * do not autoescape a second time when applying filters,
                         * and charge any filter expansion to max_output_bytes (#1896). */
                        size_t orig_len = super_rendered->size;
                        bool filter_oom = false;
                        cwist_sstring *filtered = apply_filters_impl(
                            super_rendered->data ? super_rendered->data : "", NULL, filter, false,
                            &filter_oom);
                        cwist_sstring_destroy(super_rendered);
                        if (filter_oom) {
                            template_report_error(source, opening, CWIST_TEMPLATE_ERROR_NO_MEMORY);
                            goto fail;
                        }
                        if (filtered) {
                            size_t extra =
                                filtered->size > orig_len ? filtered->size - orig_len : 0;
                            if (extra > 0 && !budget_consume_bytes(source, opening, extra)) {
                                cwist_sstring_destroy(filtered);
                                goto fail;
                            }
                            bool ok = template_append_len(
                                output, filtered->data ? filtered->data : "", filtered->size);
                            cwist_sstring_destroy(filtered);
                            if (!ok) {
                                template_report_error(source, opening,
                                                      CWIST_TEMPLATE_ERROR_NO_MEMORY);
                                goto fail;
                            }
                        }
                    } else {
                        bool ok = template_append_len(
                            output, super_rendered->data ? super_rendered->data : "",
                            super_rendered->size);
                        cwist_sstring_destroy(super_rendered);
                        if (!ok) {
                            template_report_error(source, opening, CWIST_TEMPLATE_ERROR_NO_MEMORY);
                            goto fail;
                        }
                    }
                    p += 2;
                    start = p;
                    break;
                }

                const cJSON *value = get_value_from_context(context, scope, trimmed_var);
                char num_str[64] = {0};
                const char *raw = value ? json_scalar_text(value, num_str, sizeof(num_str)) : NULL;
                if (raw || filter) {
                    bool filter_oom = false;
                    cwist_sstring *filtered = apply_filters(raw, value, filter, &filter_oom);
                    if (filter_oom) {
                        template_report_error(source, opening, CWIST_TEMPLATE_ERROR_NO_MEMORY);
                        goto fail;
                    }
                    if (filtered) {
                        bool ok = template_append_budget_len(
                            output, filtered->data ? filtered->data : "", filtered->size, source,
                            opening);
                        cwist_sstring_destroy(filtered);
                        if (!ok) goto fail;
                    }
                }
                p += 2;
                start = p;
                break;
            }

            case '%': { /* Tag: {% ... %} */
                if (!template_append_budget_len(output, start, (size_t)(p - start), source, p))
                    goto fail;
                p += 2;
                const char *tag_start = p;
                p = find_tag_end(p, '%');
                if (!p) {
                    template_report_error(source, opening, CWIST_TEMPLATE_ERROR_UNCLOSED_TAG);
                    goto fail;
                }

                char tag[TEMPLATE_MAX_TAG] = {0};
                size_t tag_len = (size_t)(p - tag_start);
                if (tag_len >= sizeof(tag)) {
                    template_report_error(source, opening, CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
                    goto fail;
                }
                memcpy(tag, tag_start, tag_len);
                p += 2; /* past "%}": start of a block body, or of the text after the tag */

                char *cmd_start = tag;
                while (*cmd_start && isspace((unsigned char)*cmd_start)) cmd_start++;
                size_t cmd_len = strcspn(cmd_start, TAG_DELIMS);
                template_tag_kind kind = cmd_len ? classify_command(cmd_start, cmd_len) : TAG_NONE;
                char *arg_rest = cmd_start + cmd_len;

                switch (kind) {
                    case TAG_IF: {
                        if_branch_list branches;
                        if_branch_list_init(&branches);
                        const char *block_end =
                            find_block_end(p, opening, TAG_IF, &branches, source);
                        if (!block_end) {
                            if_branch_list_free(&branches);
                            goto fail;
                        }

                        bool cond = false;
                        bool expr_oom = false;
                        if (!eval_if_expr(arg_rest, context, scope, &cond, &expr_oom)) {
                            if_branch_list_free(&branches);
                            template_report_error(source, opening,
                                                  expr_oom ? CWIST_TEMPLATE_ERROR_NO_MEMORY
                                                           : CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
                            goto fail;
                        }

                        const char *branch = NULL;
                        bool branch_allow_else = false;
                        if (cond) {
                            branch = p;
                            branch_allow_else = (branches.count > 0);
                        } else {
                            for (size_t bi = 0; bi < branches.count; bi++) {
                                if (branches.items[bi].is_else) {
                                    branch = branches.items[bi].tag_end + 2;
                                    branch_allow_else = false;
                                    break;
                                }
                                const char *et_start = branches.items[bi].tag_pos + 2;
                                size_t et_len = (size_t)(branches.items[bi].tag_end - et_start);
                                char elif_buf[TEMPLATE_MAX_TAG] = {0};
                                if (et_len >= sizeof(elif_buf)) {
                                    const char *err_pos = branches.items[bi].tag_pos;
                                    if_branch_list_free(&branches);
                                    template_report_error(source, err_pos,
                                                          CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
                                    goto fail;
                                }
                                memcpy(elif_buf, et_start, et_len);
                                char *ep = elif_buf;
                                while (*ep && isspace((unsigned char)*ep)) ep++;
                                ep += strcspn(ep, TAG_DELIMS); /* skip "elif" */
                                if (!eval_if_expr(ep, context, scope, &cond, &expr_oom)) {
                                    const char *err_pos = branches.items[bi].tag_pos;
                                    if_branch_list_free(&branches);
                                    template_report_error(
                                        source, err_pos,
                                        expr_oom ? CWIST_TEMPLATE_ERROR_NO_MEMORY
                                                 : CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
                                    goto fail;
                                }
                                if (cond) {
                                    branch = branches.items[bi].tag_end + 2;
                                    branch_allow_else = (bi + 1 < branches.count);
                                    break;
                                }
                            }
                        }
                        if_branch_list_free(&branches);

                        if (branch) {
                            if (depth >= CWIST_TEMPLATE_MAX_DEPTH) {
                                template_report_error(source, opening, CWIST_TEMPLATE_ERROR_DEPTH);
                                goto fail;
                            }
                            if (!append_block(output, branch, context, scope, depth + 1, source,
                                              TAG_ENDIF, branch_allow_else))
                                goto fail;
                        }
                        p = strstr(block_end, "%}") + 2;
                        break;
                    }

                    case TAG_FOR: {
                        char *tag_saveptr = NULL;
                        char *item_name = strtok_r(arg_rest, TAG_DELIMS, &tag_saveptr);
                        strtok_r(NULL, TAG_DELIMS, &tag_saveptr); /* "in" */
                        char *array_name = strtok_r(NULL, TAG_DELIMS, &tag_saveptr);
                        const cJSON *array =
                            (array_name && (context || scope))
                                ? get_value_from_context(context, scope, array_name)
                                : NULL;

                        const char *block_end = find_block_end(p, opening, TAG_FOR, NULL, source);
                        if (!block_end) goto fail;

                        if (item_name && cJSON_IsArray(array)) {
                            int total = cJSON_GetArraySize(array);
                            if (total > 0 && depth >= CWIST_TEMPLATE_MAX_DEPTH) {
                                template_report_error(source, opening, CWIST_TEMPLATE_ERROR_DEPTH);
                                goto fail;
                            }
                            /* Bind loop metadata and item variable in a lexical scope chain
                             * without deep-cloning context on every iteration. */
                            static char k_index[] = "index";
                            static char k_index0[] = "index0";
                            static char k_first[] = "first";
                            static char k_last[] = "last";
                            static char k_length[] = "length";
                            int idx = 0;
                            const cJSON *item;
                            cJSON_ArrayForEach(item, array) {
                                cJSON f_index = {0}, f_index0 = {0}, f_first = {0};
                                cJSON f_last = {0}, f_length = {0}, loop_obj = {0};

                                f_index.string = k_index;
                                f_index.type = cJSON_Number;
                                f_index.valueint = idx + 1;
                                f_index.valuedouble = (double)(idx + 1);
                                f_index.next = &f_index0;

                                f_index0.string = k_index0;
                                f_index0.type = cJSON_Number;
                                f_index0.valueint = idx;
                                f_index0.valuedouble = (double)idx;
                                f_index0.prev = &f_index;
                                f_index0.next = &f_first;

                                f_first.string = k_first;
                                f_first.type = (idx == 0) ? cJSON_True : cJSON_False;
                                f_first.prev = &f_index0;
                                f_first.next = &f_last;

                                f_last.string = k_last;
                                f_last.type = (idx + 1 == total) ? cJSON_True : cJSON_False;
                                f_last.prev = &f_first;
                                f_last.next = &f_length;

                                f_length.string = k_length;
                                f_length.type = cJSON_Number;
                                f_length.valueint = total;
                                f_length.valuedouble = (double)total;
                                f_length.prev = &f_last;

                                loop_obj.type = cJSON_Object;
                                loop_obj.child = &f_index;

                                const template_scope loop_meta_scope = {
                                    .name = "loop",
                                    .value = &loop_obj,
                                    .parent = scope,
                                };
                                const template_scope loop_scope = {
                                    .name = item_name,
                                    .value = item,
                                    .parent = &loop_meta_scope,
                                };
                                if (!append_block(output, p, context, &loop_scope, depth + 1,
                                                  source, TAG_ENDFOR, false))
                                    goto fail;
                                idx++;
                            }
                        }
                        p = strstr(block_end, "%}") + 2;
                        break;
                    }

                    case TAG_INCLUDE: {
                        char *path = extract_tag_path(arg_rest);
                        if (!path) {
                            template_report_error(source, opening,
                                                  CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
                            goto fail;
                        }

                        if (!budget_consume_step(source, opening)) goto fail;

                        /* Resolve against the including file's directory so relative
                         * includes do not depend on the process working directory. */
                        char *resolved = (char *)cwist_alloc(PATH_MAX);
                        if (!resolved) {
                            template_report_error(source, opening, CWIST_TEMPLATE_ERROR_NO_MEMORY);
                            goto fail;
                        }
                        if (!resolve_include_path(source->base_dir, path, resolved, PATH_MAX)) {
                            cwist_free(resolved);
                            template_report_error(source, opening,
                                                  CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
                            goto fail;
                        }
                        cwist_sstring *included = render_file_internal(resolved, context, scope,
                                                                       depth + 1, source, opening,
                                                                       false);
                        cwist_free(resolved);
                        if (!included) goto fail;
                        bool appended = template_append_len(
                            output, included->data ? included->data : "", included->size);
                        cwist_sstring_destroy(included);
                        if (!appended) {
                            template_report_error(source, opening, CWIST_TEMPLATE_ERROR_NO_MEMORY);
                            goto fail;
                        }
                        break;
                    }

                    case TAG_BLOCK: {
                        char *tag_saveptr = NULL;
                        char *bname = strtok_r(arg_rest, TAG_DELIMS, &tag_saveptr);
                        const char *block_end = find_block_end(p, opening, TAG_BLOCK, NULL, source);
                        if (!block_end) goto fail;

                        const template_block_entry *override =
                            bname ? find_block_override(source->blocks, bname) : NULL;
                        bool same_origin = block_entry_same_origin(source, override, p);
                        if (override && override->content && !same_origin) {
                            if (depth >= CWIST_TEMPLATE_MAX_DEPTH) {
                                template_report_error(source, opening, CWIST_TEMPLATE_ERROR_DEPTH);
                                goto fail;
                            }
                            const template_super_ctx sc = {
                                .block_name = bname,
                                .next_override =
                                    find_next_block_override(override->next, bname, source, p),
                                .base_body = p,
                                .base_source = source,
                                .parent = source->super_ctx,
                            };
                            template_source override_source = *source;
                            override_source.text = override->content;
                            override_source.text_offset = override->content_offset;
                            override_source.file_path = override->file_path;
                            override_source.base_dir = override->base_dir;
                            override_source.super_ctx = &sc;
                            if (!append_block(output, override->content, context, scope, depth + 1,
                                              &override_source, TAG_NONE, false))
                                goto fail;
                        } else {
                            if (depth >= CWIST_TEMPLATE_MAX_DEPTH) {
                                template_report_error(source, opening, CWIST_TEMPLATE_ERROR_DEPTH);
                                goto fail;
                            }
                            template_source local_source = *source;
                            local_source.super_ctx = NULL;
                            if (!append_block(output, p, context, scope, depth + 1, &local_source,
                                              TAG_ENDBLOCK, false))
                                goto fail;
                        }
                        p = strstr(block_end, "%}") + 2;
                        break;
                    }

                    case TAG_RAW: {
                        while (*arg_rest && isspace((unsigned char)*arg_rest)) arg_rest++;
                        if (*arg_rest != '\0') {
                            template_report_error(source, opening,
                                                  CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
                            goto fail;
                        }
                        const char *raw_end = find_raw_end(p);
                        if (!raw_end) {
                            template_report_error(source, opening,
                                                  CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK);
                            goto fail;
                        }
                        if (!template_append_budget_len(output, p, (size_t)(raw_end - p), source,
                                                        opening))
                            goto fail;
                        p = strstr(raw_end, "%}") + 2;
                        break;
                    }

                    case TAG_ENDRAW:
                        template_report_error(source, opening, CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK);
                        goto fail;

                    case TAG_EXTENDS:
                        template_report_error(source, opening,
                                              CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
                        goto fail;

                    case TAG_ELIF:
                    case TAG_ELSE:
                        if (source->allow_else) {
                            *template_str = p;
                            return output;
                        }
                        template_report_error(source, opening, CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK);
                        goto fail;

                    case TAG_ENDIF:
                    case TAG_ENDFOR:
                    case TAG_ENDBLOCK:
                        if (kind == source->expected_end) {
                            *template_str = p;
                            return output;
                        }
                        template_report_error(source, opening, CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK);
                        goto fail;

                    case TAG_NONE:
                        template_report_error(source, opening,
                                              CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
                        goto fail;
                }
                start = p;
                break;
            }

            default: p++; break;
        }
    }

    if (!template_append_budget_len(output, start, (size_t)(p - start), source, p)) goto fail;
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
 * includes resolve against the process working directory. Use
 * cwist_template_render_file() when file-relative includes are needed.
 *
 * @param template_str Template source to render.
 * @param context JSON object supplying values for substitutions and control flow.
 * @return Heap-allocated rendered output, or NULL on failure.
 */
cwist_sstring *cwist_template_render(const char *template_str, const cJSON *context) {
    return cwist_template_render_ex(template_str, context, NULL);
}

cwist_sstring *cwist_template_render_ex(const char *template_str, const cJSON *context,
                                        cwist_template_error_t *error) {
    if (error) memset(error, 0, sizeof(*error));
    template_budget budget = {CWIST_TEMPLATE_MAX_STEPS, 0, CWIST_TEMPLATE_MAX_OUTPUT_BYTES, 0,
                              CWIST_TEMPLATE_MAX_BLOCK_BYTES};
    const template_source source = {
        .text = template_str,
        .text_offset = 0,
        .file_path = NULL,
        .base_dir = NULL,
        .include_root = NULL,
        .error = error,
        .blocks = NULL,
        .extends_allowed = true,
        .budget = &budget,
        .expected_end = TAG_NONE,
        .allow_else = false,
    };
    const char *p = template_str;
    return render_internal(&p, context, NULL, 0, &source);
}

/**
 * @brief Canonicalize @p include_root into @p out, reporting a bad root.
 *
 * Bare-metal builds have no realpath(), so they cannot enforce a root and
 * refuse every one instead of rendering unconfined.
 */
static bool canonical_root(const char *include_root, char out[PATH_MAX],
                           cwist_template_error_t *error) {
#if defined(CWIST_BAREMETAL)
    (void)include_root;
    (void)out;
#else
    if (include_root && realpath(include_root, out)) return true;
#endif
    const template_source source = {
        .text = NULL,
        .text_offset = 0,
        .file_path = NULL,
        .base_dir = NULL,
        .include_root = NULL,
        .error = error,
        .blocks = NULL,
        .extends_allowed = false,
        .budget = NULL,
        .expected_end = TAG_NONE,
        .allow_else = false,
    };
    template_report_error(&source, NULL, CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
    return false;
}

cwist_sstring *cwist_template_render_rooted(const char *template_str, const cJSON *context,
                                            const char *include_root,
                                            cwist_template_error_t *error) {
    if (error) memset(error, 0, sizeof(*error));
    char root[PATH_MAX];
    if (!canonical_root(include_root, root, error)) return NULL;
    template_budget budget = {CWIST_TEMPLATE_MAX_STEPS, 0, CWIST_TEMPLATE_MAX_OUTPUT_BYTES, 0,
                              CWIST_TEMPLATE_MAX_BLOCK_BYTES};
    const template_source source = {
        .text = template_str,
        .text_offset = 0,
        .file_path = NULL,
        .base_dir = root,
        .include_root = root,
        .error = error,
        .blocks = NULL,
        .extends_allowed = true,
        .budget = &budget,
        .expected_end = TAG_NONE,
        .allow_else = false,
    };
    const char *p = template_str;
    return render_internal(&p, context, NULL, 0, &source);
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
#if !defined(CWIST_BAREMETAL)
static bool strip_prefix_dir(const char *path, const char *prefix, const char **out_rel) {
    if (!path || !prefix) return false;
    size_t plen = strlen(prefix);
    while (plen > 1 && prefix[plen - 1] == '/') plen--;
    if (plen == 1 && prefix[0] == '/') {
        if (path[0] == '/') {
            *out_rel = path + 1;
            return true;
        }
        return false;
    }
    if (strncmp(path, prefix, plen) == 0 && path[plen] == '/') {
        *out_rel = path + plen + 1;
        return true;
    }
    return false;
}

static bool normalize_abs_path(const char *path, char out[PATH_MAX]) {
    if (!path || !path[0]) return false;
    char joined[PATH_MAX];
    const char *raw = path;
    if (path[0] != '/') {
        char cwd[PATH_MAX];
        if (!getcwd(cwd, sizeof(cwd))) return false;
        int n = snprintf(joined, sizeof(joined), "%s/%s", cwd, path);
        if (n < 0 || (size_t)n >= sizeof(joined)) return false;
        raw = joined;
    }

    size_t len = 1;
    out[0] = '/';
    out[1] = '\0';

    const char *p = raw;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *slash = strchr(p, '/');
        size_t comp_len = slash ? (size_t)(slash - p) : strlen(p);
        if (comp_len == 1 && p[0] == '.') {
            /* current directory */
        } else if (comp_len == 2 && p[0] == '.' && p[1] == '.') {
            if (len > 1) {
                while (len > 1 && out[len - 1] != '/') len--;
                if (len > 1) len--;
                out[len] = '\0';
            }
        } else {
            size_t need = (len > 1 ? 1 : 0) + comp_len;
            if (need >= PATH_MAX - len) return false;
            if (len > 1) out[len++] = '/';
            memcpy(out + len, p, comp_len);
            len += comp_len;
            out[len] = '\0';
        }
        p = slash ? slash : p + comp_len;
    }
    return true;
}

static cwist_template_error_code_t classify_missing_confined(const char *root, const char *path) {
    char norm[PATH_MAX];
    if (!normalize_abs_path(path, norm)) return CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT;

    char prefix[PATH_MAX];
    char resolved_prefix[PATH_MAX];
    snprintf(prefix, sizeof(prefix), "%s", norm);
    size_t cut = strlen(prefix);
    while (cut > 0) {
        if (realpath(prefix, resolved_prefix)) break;
        while (cut > 1 && prefix[cut - 1] != '/') cut--;
        if (cut > 1) cut--;
        prefix[cut] = '\0';
        if (cut == 1 && prefix[0] == '/') {
            if (!realpath("/", resolved_prefix)) return CWIST_TEMPLATE_ERROR_IO;
            break;
        }
    }

    const char *suffix = norm + cut;
    char effective[PATH_MAX];
    int n;
    if (strcmp(resolved_prefix, "/") == 0 && suffix[0] == '/') {
        n = snprintf(effective, sizeof(effective), "%s", suffix);
    } else {
        n = snprintf(effective, sizeof(effective), "%s%s", resolved_prefix, suffix);
    }
    if (n < 0 || (size_t)n >= sizeof(effective)) return CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT;

    if (!cwist_file_path_is_inside(effective, root) || strcmp(effective, root) == 0) {
        return CWIST_TEMPLATE_ERROR_FORBIDDEN;
    }
    struct stat lst;
    if (lstat(effective, &lst) == 0 && S_ISLNK(lst.st_mode)) {
        return CWIST_TEMPLATE_ERROR_FORBIDDEN;
    }
    return CWIST_TEMPLATE_ERROR_IO;
}
#endif

/**
 * @brief Open a template file inside @p root without realpath()-to-open TOCTOU.
 *
 * Canonicalizes @p path with realpath() so legitimate intra-root ".." relative
 * paths (e.g. "../layouts/base.html") resolve cleanly, verifies the canonical
 * target lies strictly inside @p root, and then walks each canonical component
 * relative to @p root using openat() with O_NOFOLLOW | O_CLOEXEC.
 * Kept out of line so the PATH_MAX buffers are not part of every recursive
 * render frame.
 */
static TEMPLATE_NOINLINE FILE *open_confined(const char *root, const char *path,
                                             cwist_template_error_code_t *code) {
#if defined(CWIST_BAREMETAL)
    /* No realpath() or openat() in newlib; canonical_root() already refused the root. */
    (void)root;
    (void)path;
    *code = CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT;
    return NULL;
#else
    if (!root || !path || root[0] != '/') {
        *code = CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT;
        return NULL;
    }

    char canonical[PATH_MAX];
    if (!realpath(path, canonical)) {
        int err = errno;
        if (err == ELOOP || err == EACCES || err == EPERM) {
            *code = CWIST_TEMPLATE_ERROR_FORBIDDEN;
        } else if (err == ENAMETOOLONG) {
            *code = CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT;
        } else if (err == ENOENT || err == ENOTDIR) {
            *code = classify_missing_confined(root, path);
        } else {
            *code = CWIST_TEMPLATE_ERROR_IO;
        }
        return NULL;
    }

    const char *rel = NULL;
    if (!cwist_file_path_is_inside(canonical, root) || !strip_prefix_dir(canonical, root, &rel)) {
        *code = CWIST_TEMPLATE_ERROR_FORBIDDEN;
        return NULL;
    }

    int dir_flags = O_RDONLY | O_NOFOLLOW | O_CLOEXEC;
#ifdef O_DIRECTORY
    dir_flags |= O_DIRECTORY;
#endif
    int dir_fd = open(root, dir_flags);
    if (dir_fd < 0) {
        int err = errno;
        if (err == ENOTDIR) {
            struct stat lst;
            if (lstat(root, &lst) == 0 && S_ISLNK(lst.st_mode)) err = ELOOP;
        }
        *code = (err == ELOOP || err == EACCES || err == EPERM)
                    ? CWIST_TEMPLATE_ERROR_FORBIDDEN
                    : CWIST_TEMPLATE_ERROR_IO;
        return NULL;
    }
#ifndef O_DIRECTORY
    struct stat root_st;
    if (fstat(dir_fd, &root_st) != 0 || !S_ISDIR(root_st.st_mode)) {
        close(dir_fd);
        *code = CWIST_TEMPLATE_ERROR_IO;
        return NULL;
    }
#endif

    char comp[PATH_MAX];
    const char *p = rel;
    int file_fd = -1;
    for (;;) {
        while (*p == '/') p++;
        if (*p == '\0') {
            close(dir_fd);
            *code = CWIST_TEMPLATE_ERROR_FORBIDDEN;
            return NULL;
        }
        const char *slash = strchr(p, '/');
        size_t comp_len = slash ? (size_t)(slash - p) : strlen(p);
        if (comp_len >= sizeof(comp)) {
            close(dir_fd);
            *code = CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT;
            return NULL;
        }
        memcpy(comp, p, comp_len);
        comp[comp_len] = '\0';

        if (strcmp(comp, ".") == 0) {
            p = slash ? slash : p + comp_len;
            continue;
        }
        if (strcmp(comp, "..") == 0) {
            close(dir_fd);
            *code = CWIST_TEMPLATE_ERROR_FORBIDDEN;
            return NULL;
        }

        const char *rest = slash ? slash : "";
        while (*rest == '/') rest++;
        bool is_last = (*rest == '\0');
        if (slash && is_last) {
            /* Trailing slash names a directory, not a template file. */
            close(dir_fd);
            *code = CWIST_TEMPLATE_ERROR_FORBIDDEN;
            return NULL;
        }

        if (!is_last) {
            int next_fd = openat(dir_fd, comp, dir_flags);
            if (next_fd < 0) {
                int err = errno;
                if (err == ENOTDIR) {
                    struct stat lst;
                    if (fstatat(dir_fd, comp, &lst, AT_SYMLINK_NOFOLLOW) == 0 &&
                        S_ISLNK(lst.st_mode))
                        err = ELOOP;
                }
                close(dir_fd);
                *code = (err == ELOOP || err == EACCES || err == EPERM)
                            ? CWIST_TEMPLATE_ERROR_FORBIDDEN
                            : CWIST_TEMPLATE_ERROR_IO;
                return NULL;
            }
            close(dir_fd);
#ifndef O_DIRECTORY
            struct stat dir_st;
            if (fstat(next_fd, &dir_st) != 0 || !S_ISDIR(dir_st.st_mode)) {
                close(next_fd);
                *code = CWIST_TEMPLATE_ERROR_IO;
                return NULL;
            }
#endif
            dir_fd = next_fd;
            p = rest;
        } else {
            file_fd = openat(dir_fd, comp, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
            close(dir_fd);
            if (file_fd < 0) {
                *code = (errno == ELOOP || errno == EACCES || errno == EPERM)
                            ? CWIST_TEMPLATE_ERROR_FORBIDDEN
                            : CWIST_TEMPLATE_ERROR_IO;
                return NULL;
            }
            break;
        }
    }

    struct stat st;
    if (fstat(file_fd, &st) != 0) {
        close(file_fd);
        *code = CWIST_TEMPLATE_ERROR_IO;
        return NULL;
    }
    if (!S_ISREG(st.st_mode)) {
        close(file_fd);
        *code = CWIST_TEMPLATE_ERROR_FORBIDDEN;
        return NULL;
    }

    FILE *f = fdopen(file_fd, "rb");
    if (!f) {
        close(file_fd);
        *code = CWIST_TEMPLATE_ERROR_IO;
    }
    return f;
#endif
}

static cwist_sstring *render_file_internal(const char *file_path, const cJSON *context,
                                           const template_scope *scope, int depth,
                                           const template_source *parent, const char *include_tag,
                                           bool inherit_blocks) {
    if (!file_path || depth > CWIST_TEMPLATE_MAX_DEPTH) {
        template_report_error(parent, include_tag,
                              file_path ? CWIST_TEMPLATE_ERROR_DEPTH
                                        : CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
        return NULL;
    }
    cwist_template_error_code_t code = CWIST_TEMPLATE_ERROR_IO;
    bool confine = parent->include_root != NULL && (depth > 0 || include_tag != NULL);
    FILE *f = confine ? open_confined(parent->include_root, file_path, &code)
                      : fopen(file_path, "rb");
    if (!f) {
        template_report_error(parent, include_tag, code);
        if (code == CWIST_TEMPLATE_ERROR_IO) perror("Failed to open template file");
        return NULL;
    }

    char *template_str = NULL;
    long len;
    if (fseek(f, 0, SEEK_END) != 0 || (len = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0)
        goto fail_close;
    if ((unsigned long)len > CWIST_TEMPLATE_MAX_FILE_BYTES) {
        code = CWIST_TEMPLATE_ERROR_NO_MEMORY;
        goto fail_close;
    }

    template_str = cwist_alloc((size_t)len + 1);
    if (!template_str) {
        code = CWIST_TEMPLATE_ERROR_NO_MEMORY;
        goto fail_close;
    }

    size_t read_len = fread(template_str, 1, (size_t)len, f);
    bool read_failed = read_len != (size_t)len || ferror(f);
    if (fclose(f) != 0 || read_failed) goto fail;
    template_str[read_len] = '\0';

    char *dir_buf = (char *)cwist_alloc(PATH_MAX);
    if (!dir_buf) {
        code = CWIST_TEMPLATE_ERROR_NO_MEMORY;
        goto fail;
    }
    path_dirname(file_path, dir_buf, PATH_MAX);

    const template_source source = {
        .text = template_str,
        .text_offset = 0,
        .file_path = file_path,
        .base_dir = dir_buf,
        .include_root = parent->include_root,
        .error = parent->error,
        .blocks = inherit_blocks ? parent->blocks : NULL,
        .extends_allowed = true,
        .budget = parent->budget,
        .expected_end = TAG_NONE,
        .allow_else = false,
    };
    const char *p = template_str;
    cwist_sstring *rendered = render_internal(&p, context, scope, depth, &source);
    cwist_free(dir_buf);
    cwist_free(template_str);
    return rendered;

fail_close:
    fclose(f);
fail:
    template_report_error(parent, include_tag, code);
    cwist_free(template_str);
    return NULL;
}

cwist_sstring *cwist_template_render_file(const char *file_path, const cJSON *context) {
    return cwist_template_render_file_ex(file_path, context, NULL);
}

cwist_sstring *cwist_template_render_file_ex(const char *file_path, const cJSON *context,
                                             cwist_template_error_t *error) {
    if (error) memset(error, 0, sizeof(*error));
    template_budget budget = {CWIST_TEMPLATE_MAX_STEPS, 0, CWIST_TEMPLATE_MAX_OUTPUT_BYTES, 0,
                              CWIST_TEMPLATE_MAX_BLOCK_BYTES};
    const template_source source = {
        .text = NULL,
        .text_offset = 0,
        .file_path = file_path,
        .base_dir = NULL,
        .include_root = NULL,
        .error = error,
        .blocks = NULL,
        .extends_allowed = false,
        .budget = &budget,
        .expected_end = TAG_NONE,
        .allow_else = false,
    };
    return render_file_internal(file_path, context, NULL, 0, &source, NULL, false);
}

cwist_sstring *cwist_template_render_file_rooted(const char *file_path, const cJSON *context,
                                                 const char *include_root,
                                                 cwist_template_error_t *error) {
    if (error) memset(error, 0, sizeof(*error));
    if (!file_path) {
        const template_source source = {
            .text = NULL,
            .text_offset = 0,
            .file_path = NULL,
            .base_dir = NULL,
            .include_root = NULL,
            .error = error,
            .blocks = NULL,
            .extends_allowed = false,
            .budget = NULL,
            .expected_end = TAG_NONE,
            .allow_else = false,
        };
        template_report_error(&source, NULL, CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
        return NULL;
    }
    char root[PATH_MAX];
    if (!canonical_root(include_root, root, error)) return NULL;
#if defined(CWIST_BAREMETAL)
    (void)context;
    return NULL;
#else
    template_budget budget = {CWIST_TEMPLATE_MAX_STEPS, 0, CWIST_TEMPLATE_MAX_OUTPUT_BYTES, 0,
                              CWIST_TEMPLATE_MAX_BLOCK_BYTES};
    const template_source source = {
        .text = NULL,
        .text_offset = 0,
        .file_path = file_path,
        .base_dir = NULL,
        .include_root = root,
        .error = error,
        .blocks = NULL,
        .extends_allowed = false,
        .budget = &budget,
        .expected_end = TAG_NONE,
        .allow_else = false,
    };
    return render_file_internal(file_path, context, NULL, 0, &source, NULL, false);
#endif
}
