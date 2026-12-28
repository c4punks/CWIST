#include <cwist/core/html/builder.h>
#include <cwist/core/sstring/sstring.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>

#ifdef CWIST_TEST_WRAP
static int fail_alloc;
void *__real_cwist_alloc(size_t size);
void *__wrap_cwist_alloc(size_t size) {
    if (fail_alloc) return NULL;
    return __real_cwist_alloc(size);
}

static void test_render_allocation_failure(void) {
    cwist_html_element_t *el = cwist_html_element_create("div");
    assert(el != NULL);
    cwist_html_element_set_text(el, "text");
    fail_alloc = 2;
    assert(cwist_html_render(el) == NULL);
    fail_alloc = 0;
    cwist_html_element_destroy(el);
}
#endif

void test_basic_element(void) {
    cwist_html_element_t *div = cwist_html_element_create("div");
    assert(div != NULL);
    cwist_html_element_add_attr(div, "id", "container");
    cwist_html_element_add_class(div, "main-box");
    cwist_html_element_set_text(div, "Hello World");

    cwist_sstring *rendered = cwist_html_render(div);
    assert(rendered != NULL && rendered->data != NULL);
    assert(strstr(rendered->data, "<div") != NULL);
    assert(strstr(rendered->data, "id=\"container\"") != NULL);
    assert(strstr(rendered->data, "class=\"main-box\"") != NULL);
    assert(strstr(rendered->data, ">Hello World</div>") != NULL);

    cwist_sstring_destroy(rendered);
    cwist_html_element_destroy(div);
    printf("Passed test_basic_element\n");
}

void test_attribute_escaping(void) {
    cwist_html_element_t *input = cwist_html_element_create("input");
    assert(input != NULL);
    /* Attribute value containing quotes and special chars */
    cwist_html_element_add_attr(input, "value", "attack\" onclick=\"evil()\" & 'more'");
    cwist_html_element_add_attr(input, "name", "safe_name");

    cwist_sstring *rendered = cwist_html_render(input);
    assert(rendered != NULL && rendered->data != NULL);
    /* Should NOT contain raw unescaped quotes inside value */
    assert(strstr(rendered->data, "attack&quot; onclick=&quot;evil()&quot; &amp; &#39;more&#39;") !=
           NULL);

    cwist_sstring_destroy(rendered);
    cwist_html_element_destroy(input);
    printf("Passed test_attribute_escaping\n");
}

void test_boolean_and_numeric_attributes(void) {
    cwist_html_element_t *btn = cwist_html_element_create("button");
    assert(btn != NULL);
    cJSON_AddTrueToObject(btn->attributes, "disabled");
    cJSON_AddNumberToObject(btn->attributes, "tabindex", 2);

    cwist_sstring *rendered = cwist_html_render(btn);
    assert(rendered != NULL && rendered->data != NULL);
    assert(strstr(rendered->data, " disabled") != NULL);
    assert(strstr(rendered->data, "tabindex=\"2\"") != NULL);

    cwist_sstring_destroy(rendered);
    cwist_html_element_destroy(btn);
    printf("Passed test_boolean_and_numeric_attributes\n");
}

void test_nested_children_and_null_safety(void) {
    /* Null safety */
    assert(cwist_html_render(NULL) == NULL);
    cwist_html_element_destroy(NULL);
    cwist_html_element_add_attr(NULL, "k", "v");
    cwist_html_element_set_id(NULL, "id");
    cwist_html_element_add_class(NULL, "cls");
    cwist_html_element_set_text(NULL, "txt");
    cwist_html_element_add_child(NULL, NULL);

    /* Nested tree */
    cwist_html_element_t *parent = cwist_html_element_create("ul");
    cwist_html_element_t *li1 = cwist_html_element_create("li");
    cwist_html_element_set_text(li1, "Item 1 & 2");
    cwist_html_element_t *li2 = cwist_html_element_create("li");
    cwist_html_element_set_text(li2, "Item 3");

    cwist_html_element_add_child(parent, li1);
    cwist_html_element_add_child(parent, li2);

    cwist_sstring *rendered = cwist_html_render(parent);
    assert(rendered != NULL && rendered->data != NULL);
    assert(strstr(rendered->data, "<li>Item 1 &amp; 2</li>") != NULL);
    assert(strstr(rendered->data, "<li>Item 3</li>") != NULL);
    assert(strstr(rendered->data, "</ul>") != NULL);

    cwist_sstring_destroy(rendered);
    cwist_html_element_destroy(parent);
    printf("Passed test_nested_children_and_null_safety\n");
}

void test_void_elements(void) {
    cwist_html_element_t *head = cwist_html_element_create("head");
    cwist_html_element_t *meta = cwist_html_element_create("meta");
    cwist_html_element_add_attr(meta, "charset", "utf-8");
    cwist_html_element_add_child(head, meta);
    cwist_html_element_t *link = cwist_html_element_create("LINK");
    cwist_html_element_add_attr(link, "rel", "stylesheet");
    /* Content given to a void element is not rendered (but still freed). */
    cwist_html_element_set_text(link, "ignored");
    cwist_html_element_add_child(link, cwist_html_element_create("span"));
    cwist_html_element_add_child(head, link);
    cwist_html_element_add_child(head, cwist_html_element_create("br"));
    /* Names that merely start or end like a void element are normal. */
    cwist_html_element_add_child(head, cwist_html_element_create("brx"));
    cwist_html_element_add_child(head, cwist_html_element_create("imgs"));
    cwist_html_element_add_child(head, cwist_html_element_create("b"));

    cwist_sstring *rendered = cwist_html_render(head);
    assert(rendered != NULL && rendered->data != NULL);
    assert(strcmp(rendered->data, "<head><meta charset=\"utf-8\"><LINK rel=\"stylesheet\"><br>"
                                  "<brx></brx><imgs></imgs><b></b></head>") == 0);
    cwist_sstring_destroy(rendered);
    cwist_html_element_destroy(head);
    printf("Passed test_void_elements\n");
}

static void test_invalid_names(void) {
    assert(cwist_html_element_create("x onload=alert(1)") == NULL);
    assert(cwist_html_element_create("a><script>") == NULL);
    cwist_html_element_t *custom = cwist_html_element_create("custom-element");
    assert(custom != NULL);
    cwist_html_element_destroy(custom);
    cwist_html_element_t *el = cwist_html_element_create("div");
    assert(el != NULL);
    cwist_html_element_add_attr(el, "x onload=alert(1)", "bad");
    cwist_html_element_add_attr(el, "safe", "ok");
    cJSON_AddStringToObject(el->attributes, "bad/name", "bad");
    cwist_sstring *rendered = cwist_html_render(el);
    assert(rendered != NULL);
    assert(strcmp(rendered->data, "<div safe=\"ok\"></div>") == 0);
    cwist_sstring_destroy(rendered);
    cwist_html_element_destroy(el);
    printf("Passed test_invalid_names\n");
}

static void test_raw_text_end_tag_delimiters(void) {
    cwist_html_element_t *script = cwist_html_element_create("script");
    assert(script != NULL);
    cwist_html_element_set_text(script, "</scripture> </script> </scriptx>");
    cwist_sstring *rendered = cwist_html_render(script);
    assert(rendered != NULL);
    assert(strcmp(rendered->data, "<script></scripture> <\\/script> </scriptx></script>") == 0);
    cwist_sstring_destroy(rendered);
    cwist_html_element_destroy(script);

    /* #1925-3: escape <!-- and <script inside <script> raw text (HTML5 double-escaped state). */
    script = cwist_html_element_create("script");
    assert(script != NULL);
    cwist_html_element_set_text(script, "var s = '<!-- <script>x</script>'; var t = '<!--<SCRIPT >';");
    rendered = cwist_html_render(script);
    assert(rendered != NULL);
    assert(strcmp(rendered->data,
                  "<script>var s = '<\\!-- <\\script>x<\\/script>'; "
                  "var t = '<\\!--<\\SCRIPT >';</script>") == 0);
    cwist_sstring_destroy(rendered);
    cwist_html_element_destroy(script);

    /* Child elements attached to raw-text elements (<script>, <style>) must not be rendered. */
    script = cwist_html_element_create("script");
    cwist_html_element_t *nested = cwist_html_element_create("script");
    cwist_html_element_set_text(nested, "evil()");
    cwist_html_element_add_child(script, nested);
    cwist_html_element_set_text(script, "ok();");
    rendered = cwist_html_render(script);
    assert(rendered != NULL);
    assert(strcmp(rendered->data, "<script>ok();</script>") == 0);
    cwist_sstring_destroy(rendered);
    cwist_html_element_destroy(script);

    cwist_html_element_t *style = cwist_html_element_create("style");
    cwist_html_element_t *child = cwist_html_element_create("style");
    cwist_html_element_add_child(style, child);
    cwist_html_element_set_text(style, "body{color:red}");
    rendered = cwist_html_render(style);
    assert(rendered != NULL);
    assert(strcmp(rendered->data, "<style>body{color:red}</style>") == 0);
    cwist_sstring_destroy(rendered);
    cwist_html_element_destroy(style);
}

/* An HTML parser drops one newline right after <pre> and <textarea>, so text
 * that starts with one needs another in front of it. */
static void test_leading_newline(void) {
    const struct {
        const char *tag;
        const char *text;
        const char *want;
    } cases[] = {
        {"textarea", "\nfoo", "<textarea>\n\nfoo</textarea>"},
        {"pre", "\n\nfoo", "<pre>\n\n\nfoo</pre>"},
        {"PRE", "\r\nfoo", "<PRE>\n\r\nfoo</PRE>"},
        {"listing", "\nfoo", "<listing>\n\nfoo</listing>"},
        {"textarea", "foo\n", "<textarea>foo\n</textarea>"},
        {"textarea", "", "<textarea></textarea>"},
        {"p", "\nfoo", "<p>\nfoo</p>"},
        {"script", "\nfoo", "<script>\nfoo</script>"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        cwist_html_element_t *el = cwist_html_element_create(cases[i].tag);
        cwist_html_element_set_text(el, cases[i].text);
        cwist_sstring *out = cwist_html_render(el);
        assert(out != NULL && strcmp(out->data, cases[i].want) == 0);
        cwist_sstring_destroy(out);
        cwist_html_element_destroy(el);
    }

    /* The first text can come from a tagless child, but not from past a tag. */
    cwist_html_element_t *pre = cwist_html_element_create("pre");
    cwist_html_element_add_child(pre, cwist_html_element_create(NULL));
    cwist_html_element_t *text = cwist_html_element_create(NULL);
    cwist_html_element_set_text(text, "\nfoo");
    cwist_html_element_add_child(pre, text);
    cwist_sstring *out = cwist_html_render(pre);
    assert(out != NULL && strcmp(out->data, "<pre>\n\nfoo</pre>") == 0);
    cwist_sstring_destroy(out);
    cwist_html_element_destroy(pre);

    pre = cwist_html_element_create("pre");
    cwist_html_element_t *code = cwist_html_element_create("code");
    cwist_html_element_set_text(code, "\nfoo");
    cwist_html_element_add_child(pre, code);
    out = cwist_html_render(pre);
    assert(out != NULL && strcmp(out->data, "<pre><code>\nfoo</code></pre>") == 0);
    cwist_sstring_destroy(out);

    /* A NULL child still makes the render fail instead of crashing. */
    pre->children[0] = NULL;
    assert(cwist_html_render(pre) == NULL);
    pre->children[0] = code;
    cwist_html_element_destroy(pre);
}

int main(void) {
#ifdef CWIST_TEST_WRAP
    test_render_allocation_failure();
#endif
    test_raw_text_end_tag_delimiters();
    test_basic_element();
    test_attribute_escaping();
    test_boolean_and_numeric_attributes();
    test_nested_children_and_null_safety();
    test_void_elements();
    test_invalid_names();
    test_leading_newline();
    printf("All HTML builder tests passed!\n");
    return 0;
}
