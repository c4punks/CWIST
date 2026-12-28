#include <cwist/core/html/builder.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/core/mem/alloc.h>
#include <cjson/cJSON.h>
#include <stdlib.h>
#include <limits.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include "../utils/number_internal.h"

/**
 * @file builder.c
 * @brief Minimal HTML tree construction and rendering helpers.
 */

static bool html_tag_name_is_valid(const char *tag) {
    if (!tag || !*tag) return true;
    for (const unsigned char *p = (const unsigned char *)tag; *p; p++) {
        if ((*p >= '0' && *p <= '9') || (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
            *p == '-')
            continue;
        return false;
    }
    return true;
}

static bool html_attr_name_is_valid(const char *name) {
    if (!name || !*name) return false;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        if (*p <= 0x20 || *p == 0x7f || *p == '"' || *p == '\'' || *p == '>' || *p == '/' ||
            *p == '=' || *p == '<')
            return false;
    }
    return true;
}

/**
 * @brief Allocate a new HTML element node for the supplied tag name.
 * @param tag Tag name to copy into the node, such as "div" or "span".
 * @return Newly allocated element, or NULL for an invalid name or allocation failure.
 */
cwist_html_element_t *cwist_html_element_create(const char *tag) {
    if (!html_tag_name_is_valid(tag)) return NULL;
    cwist_html_element_t *el = (cwist_html_element_t *)cwist_alloc(sizeof(cwist_html_element_t));
    if (!el) return NULL;
    memset(el, 0, sizeof(*el));

    el->tag = cwist_sstring_create();
    el->attributes = cJSON_CreateObject();
    if (!el->tag || !el->attributes) {
        cwist_sstring_destroy(el->tag);
        cJSON_Delete(el->attributes);
        cwist_free(el);
        return NULL;
    }
    cwist_error_t err = cwist_sstring_assign(el->tag, tag ? tag : "");
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    if (!ok) {
        cwist_html_element_destroy(el);
        return NULL;
    }

    return el;
}

#define CWIST_HTML_MAX_DEPTH 128

static void destroy_element_at(cwist_html_element_t *el, int depth) {
    if (!el || depth > CWIST_HTML_MAX_DEPTH) return;

    if (el->tag) cwist_sstring_destroy(el->tag);
    if (el->attributes) cJSON_Delete(el->attributes);

    if (el->children) {
        for (int i = 0; i < el->child_count; i++) {
            destroy_element_at(el->children[i], depth + 1);
        }
        cwist_free(el->children);
    }

    if (el->inner_text) cwist_sstring_destroy(el->inner_text);

    cwist_free(el);
}

/**
 * @brief Recursively destroy an element and every descendant it owns.
 * @param el Element tree root to release. NULL is ignored.
 */
void cwist_html_element_destroy(cwist_html_element_t *el) {
    if (!el) return;

    cwist_html_element_t *inline_stack[64];
    cwist_html_element_t **stack = inline_stack;
    size_t cap = sizeof(inline_stack) / sizeof(inline_stack[0]);
    size_t top = 0;
    bool heap_stack = false;

    stack[top++] = el;
    while (top > 0) {
        cwist_html_element_t *cur = stack[--top];
        if (!cur) continue;

        if (cur->children) {
            for (int i = 0; i < cur->child_count; i++) {
                cwist_html_element_t *child = cur->children[i];
                if (!child) continue;
                if (top == cap) {
                    if (cap > SIZE_MAX / 2 / sizeof(*stack)) {
                        destroy_element_at(child, 0);
                        continue;
                    }
                    size_t new_cap = cap * 2;
                    cwist_html_element_t **grown =
                        heap_stack ? (cwist_html_element_t **)cwist_realloc(
                                         stack, new_cap * sizeof(*stack))
                                   : (cwist_html_element_t **)cwist_alloc(new_cap * sizeof(*stack));
                    if (!grown) {
                        destroy_element_at(child, 0);
                        continue;
                    }
                    if (!heap_stack) {
                        memcpy(grown, stack, top * sizeof(*stack));
                        heap_stack = true;
                    }
                    stack = grown;
                    cap = new_cap;
                }
                stack[top++] = child;
            }
            cwist_free(cur->children);
        }

        if (cur->tag) cwist_sstring_destroy(cur->tag);
        if (cur->attributes) cJSON_Delete(cur->attributes);
        if (cur->inner_text) cwist_sstring_destroy(cur->inner_text);
        cwist_free(cur);
    }

    if (heap_stack) cwist_free(stack);
}

/**
 * @brief Insert or replace an HTML attribute on an element.
 * @param el Element to update.
 * @param key Attribute name, for example "class".
 * @param value Attribute value stored as a cJSON string node.
 */
void cwist_html_element_add_attr(cwist_html_element_t *el, const char *key, const char *value) {
    if (!el || !html_attr_name_is_valid(key) || !value || !el->attributes) return;

    if (cJSON_HasObjectItem(el->attributes, key)) {
        cJSON *str = cJSON_CreateString(value);
        if (!str) return;
        if (!cJSON_ReplaceItemInObject(el->attributes, key, str)) cJSON_Delete(str);
    } else {
        cJSON_AddStringToObject(el->attributes, key, value);
    }
}

/**
 * @brief Set the DOM id attribute for an element.
 * @param el Element to update.
 * @param id Identifier value to assign.
 */
void cwist_html_element_set_id(cwist_html_element_t *el, const char *id) {
    cwist_html_element_add_attr(el, "id", id);
}

/**
 * @brief Append a CSS class token to an element.
 * @param el Element to update.
 * @param class_name Class token to append or initialise.
 */
void cwist_html_element_add_class(cwist_html_element_t *el, const char *class_name) {
    if (!el || !class_name || !el->attributes) return;

    cJSON *cls = cJSON_GetObjectItem(el->attributes, "class");
    if (cls && cls->valuestring && *cls->valuestring) {
        cwist_sstring *s = cwist_sstring_create();
        if (!s) return;
        cwist_error_t assign_err = cwist_sstring_assign(s, cls->valuestring);
        bool ok = cwist_error_is_ok(&assign_err);
        cwist_error_dispose(&assign_err);
        cwist_error_t space_err = cwist_sstring_append(s, " ");
        ok = ok && cwist_error_is_ok(&space_err);
        cwist_error_dispose(&space_err);
        cwist_error_t append_err = cwist_sstring_append(s, class_name);
        ok = ok && cwist_error_is_ok(&append_err);
        cwist_error_dispose(&append_err);
        cJSON *updated = cJSON_CreateString(s->data ? s->data : "");
        if (!ok || !updated || !cJSON_ReplaceItemInObject(el->attributes, "class", updated)) {
            cJSON_Delete(updated);
            cwist_sstring_destroy(s);
            return;
        }
        cwist_sstring_destroy(s);
    } else {
        cwist_html_element_add_attr(el, "class", class_name);
    }
}

/**
 * @brief Replace the element's inner text payload.
 * @param el Element to update.
 * @param text Plain-text payload to store.
 */
void cwist_html_element_set_text(cwist_html_element_t *el, const char *text) {
    if (!el) return;
    const char *actual_text = text ? text : "";
    if (el->inner_text) {
        cwist_error_t err = cwist_sstring_assign(el->inner_text, actual_text);
        cwist_error_dispose(&err);
    } else {
        cwist_sstring *s = cwist_sstring_create();
        if (!s) return;
        cwist_error_t err = cwist_sstring_assign(s, actual_text);
        bool ok = cwist_error_is_ok(&err);
        cwist_error_dispose(&err);
        if (!ok) {
            cwist_sstring_destroy(s);
            return;
        }
        el->inner_text = s;
    }
}

/**
 * @brief Append a child node to an element's ordered children list.
 * @param el Parent element that will own the child.
 * @param child Child node to append.
 */
void cwist_html_element_add_child(cwist_html_element_t *el, cwist_html_element_t *child) {
    if (!el || !child) return;
    if (el->child_count < 0 || el->child_count == INT_MAX) return;

    int old_count = el->child_count;
    size_t need = 0;
    if (old_count == 0) {
        need = 4;
    } else if (old_count >= 4 && (old_count & (old_count - 1)) == 0) {
        if ((size_t)old_count > SIZE_MAX / 2 / sizeof(cwist_html_element_t *)) return;
        need = (size_t)old_count * 2;
    }
    if (need > 0) {
        cwist_html_element_t **new_children = (cwist_html_element_t **)cwist_realloc(
            el->children, sizeof(cwist_html_element_t *) * need);
        if (!new_children) return;
        el->children = new_children;
    }
    el->children[old_count] = child;
    el->child_count = old_count + 1;
}

/**
 * @brief Whether `tag` is an HTML void element, which has no end tag and no
 *        content (HTML Living Standard, "void elements").
 */
static bool is_void_element(const char *tag) {
    static const char *const void_tags[] = {"area",  "base", "br",   "col",    "embed", "hr", "img",
                                            "input", "link", "meta", "source", "track", "wbr"};
    for (size_t i = 0; i < sizeof(void_tags) / sizeof(void_tags[0]); i++) {
        const char *a = tag, *b = void_tags[i];
        while (*a && (*a | 0x20) == *b) {
            a++;
            b++;
        }
        if (*a == '\0' && *b == '\0') return true;
    }
    return false;
}

/**
 * @brief Whether `tag` is a raw text element (script, style): browsers do not
 *        decode character references inside it, so its text must not be
 *        HTML-escaped (#994).
 */
static bool is_raw_text_element(const char *tag) {
    return strcasecmp(tag, "script") == 0 || strcasecmp(tag, "style") == 0;
}

/**
 * @brief Append raw element text, keeping it from closing the element early.
 *
 * Text is copied verbatim except that "</" followed by the element's own tag
 * name (any case) becomes "<\/", which is the same text in JavaScript strings
 * and CSS but no longer an end tag to the HTML parser.
 */
static bool html_append_ok(cwist_error_t err);

static bool html_is_tag_delimiter(unsigned char c) {
    return c == '>' || c == '/' || c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static bool append_raw_text(cwist_sstring *out, const char *text, const char *tag) {
    size_t tag_len = strlen(tag);
    bool is_script = (strcasecmp(tag, "script") == 0);
    const char *start = text;
    for (const char *p = text; *p; p++) {
        if (p[0] != '<') continue;
        if (p[1] == '/' && strncasecmp(p + 2, tag, tag_len) == 0 &&
            html_is_tag_delimiter((unsigned char)p[2 + tag_len])) {
            if (!html_append_ok(cwist_sstring_append_len(out, start, (size_t)(p - start))) ||
                !html_append_ok(cwist_sstring_append(out, "<\\/")))
                return false;
            start = p + 2;
            p++;
        } else if (is_script && p[1] == '!' && p[2] == '-' && p[3] == '-') {
            /* Prevent HTML5 script data escaped / double-escaped states (WHATWG 13.2.5.18-29). */
            if (!html_append_ok(cwist_sstring_append_len(out, start, (size_t)(p - start))) ||
                !html_append_ok(cwist_sstring_append(out, "<\\")))
                return false;
            start = p + 1;
            p += 3;
        } else if (is_script && strncasecmp(p + 1, "script", 6) == 0 &&
                   html_is_tag_delimiter((unsigned char)p[7])) {
            if (!html_append_ok(cwist_sstring_append_len(out, start, (size_t)(p - start))) ||
                !html_append_ok(cwist_sstring_append(out, "<\\")))
                return false;
            start = p + 1;
            p += 6;
        }
    }
    return html_append_ok(cwist_sstring_append(out, start));
}

/**
 * @brief Serialise a node and its descendants into an output buffer.
 * @param el Current element being rendered.
 * @param out Destination buffer that receives generated markup.
 */
static bool html_append_ok(cwist_error_t err) {
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    return ok;
}

static bool html_has_tag(const cwist_html_element_t *el) {
    return el->tag && el->tag->data && *el->tag->data && html_tag_name_is_valid(el->tag->data);
}

/**
 * @brief First character the content of `el` renders to: 0 when it renders
 *        nothing, '<' when it starts with a tag.
 */
static char html_first_char(const cwist_html_element_t *el, int depth) {
    if (el->inner_text && el->inner_text->data) {
        char first = *el->inner_text->data;
        if (first != '\0') return first;
    }
    if (depth > CWIST_HTML_MAX_DEPTH || !el->children) return 0;
    for (int i = 0; i < el->child_count; i++) {
        if (!el->children[i]) continue; /* render_element() reports it */
        if (html_has_tag(el->children[i])) return '<';
        char c = html_first_char(el->children[i], depth + 1);
        if (c) return c;
    }
    return 0;
}

/**
 * @brief Whether the HTML parser drops a newline that directly follows the
 *        start tag (HTML Living Standard, "in body" insertion mode).
 */
static bool drops_leading_newline(const char *tag) {
    return strcasecmp(tag, "pre") == 0 || strcasecmp(tag, "textarea") == 0 ||
           strcasecmp(tag, "listing") == 0;
}

static bool render_element(cwist_html_element_t *el, cwist_sstring *out, int depth) {
    if (!el || !out || depth > CWIST_HTML_MAX_DEPTH) return false;

    if (html_has_tag(el)) {
        if (!html_append_ok(cwist_sstring_append(out, "<")) ||
            !html_append_ok(cwist_sstring_append(out, el->tag->data)))
            return false;
        cJSON *attr = NULL;
        cJSON_ArrayForEach(attr, el->attributes) {
            if (!attr || !html_attr_name_is_valid(attr->string)) continue;
            if (cJSON_IsString(attr) && attr->valuestring) {
                if (!html_append_ok(cwist_sstring_append(out, " ")) ||
                    !html_append_ok(cwist_sstring_append(out, attr->string)) ||
                    !html_append_ok(cwist_sstring_append(out, "=\"")) ||
                    !html_append_ok(cwist_sstring_append_escaped(out, attr->valuestring)) ||
                    !html_append_ok(cwist_sstring_append(out, "\"")))
                    return false;
            } else if (cJSON_IsTrue(attr)) {
                if (!html_append_ok(cwist_sstring_append(out, " ")) ||
                    !html_append_ok(cwist_sstring_append(out, attr->string)))
                    return false;
            } else if (cJSON_IsNumber(attr)) {
                char num_buf[64];
                cwist_number_format_double(num_buf, sizeof(num_buf), attr->valuedouble);
                if (!html_append_ok(cwist_sstring_append(out, " ")) ||
                    !html_append_ok(cwist_sstring_append(out, attr->string)) ||
                    !html_append_ok(cwist_sstring_append(out, "=\"")) ||
                    !html_append_ok(cwist_sstring_append(out, num_buf)) ||
                    !html_append_ok(cwist_sstring_append(out, "\"")))
                    return false;
            }
        }
        if (!html_append_ok(cwist_sstring_append(out, ">"))) return false;

        /* A void element cannot have content; an end tag like </br> would be
         * parsed by browsers as a second element. */
        if (is_void_element(el->tag->data)) return true;

        /* The parser drops the first newline here, so give it one to drop. */
        if (drops_leading_newline(el->tag->data)) {
            char first = html_first_char(el, depth);
            if ((first == '\n' || first == '\r') &&
                !html_append_ok(cwist_sstring_append(out, "\n")))
                return false;
        }

        bool raw_text = is_raw_text_element(el->tag->data);
        if (el->inner_text && el->inner_text->data) {
            if (raw_text) {
                if (!append_raw_text(out, el->inner_text->data, el->tag->data)) return false;
            } else if (!html_append_ok(cwist_sstring_append_escaped(out, el->inner_text->data))) {
                return false;
            }
        }

        /* Raw-text elements (<script>, <style>) cannot contain HTML child elements. */
        if (el->children && !raw_text) {
            for (int i = 0; i < el->child_count; i++) {
                if (!render_element(el->children[i], out, depth + 1)) return false;
            }
        }

        if (!html_append_ok(cwist_sstring_append(out, "</")) ||
            !html_append_ok(cwist_sstring_append(out, el->tag->data)) ||
            !html_append_ok(cwist_sstring_append(out, ">")))
            return false;
    } else {
        /* A tagless element is a fragment: its text, then its children
         * (#964). */
        if (el->inner_text && el->inner_text->data &&
            !html_append_ok(cwist_sstring_append_escaped(out, el->inner_text->data)))
            return false;
        if (el->children) {
            for (int i = 0; i < el->child_count; i++) {
                if (!render_element(el->children[i], out, depth + 1)) return false;
            }
        }
    }
    return true;
}

/**
 * @brief Render an HTML tree to a freshly allocated string buffer.
 * @param el Root element to serialise.
 * @return Rendered HTML buffer, or NULL when the root is invalid.
 */
cwist_sstring *cwist_html_render(cwist_html_element_t *el) {
    if (!el) return NULL;
    cwist_sstring *out = cwist_sstring_create();
    if (!out) return NULL;
    if (!html_append_ok(cwist_sstring_assign(out, "")) || !render_element(el, out, 0)) {
        cwist_sstring_destroy(out);
        return NULL;
    }
    return out;
}
