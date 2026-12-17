/* Template tags: loop variable scope and whitespace between words. */
#include <cwist/core/template/template.h>

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void expect_render(const char *text, const char *json, const char *expected) {
    cJSON *context = cJSON_Parse(json);
    assert(context != NULL);
    cwist_sstring *rendered = cwist_template_render(text, context);
    assert(rendered != NULL);
    if (strcmp(rendered->data, expected) != 0) {
        fprintf(stderr, "template %s\n  expected: %s\n  actual:   %s\n", text, expected,
                rendered->data);
        assert(0);
    }
    cwist_sstring_destroy(rendered);
    cJSON_Delete(context);
}

/* The loop variable shadows any context key with its name, an outer loop
 * variable included.  Names compare without case, like every lookup. */
static void test_loop_variable_shadows_context(void) {
    expect_render("{% for user in users %}{{ user.name }},{% endfor %}",
                  "{\"user\":{\"name\":\"ADMIN\"},\"users\":[{\"name\":\"a\"},{\"name\":\"b\"}]}",
                  "a,b,");
    expect_render("{% for x in rows %}{% for x in x.cells %}{{ x }}{% endfor %};{% endfor %}",
                  "{\"rows\":[{\"cells\":[1,2]},{\"cells\":[3,4]}]}", "12;34;");
    expect_render("{% for item in items %}{{ item }}{% endfor %}",
                  "{\"Item\":\"OUTER\",\"items\":[\"a\",\"b\"]}", "ab");
    /* The outer value is back after the loop. */
    expect_render("{% for user in users %}{{ user }}{% endfor %}{{ user }}",
                  "{\"user\":\"outer\",\"users\":[\"a\"]}", "aouter");
}

/* Any whitespace separates the words of a tag, a CR or a line break
 * included; the block scanner and the renderer agree on where a tag name
 * ends. */
static void test_tag_whitespace(void) {
    expect_render("{% if a %}X{% endif\r\n%}Y", "{\"a\":true}", "XY");
    expect_render("{% for x in xs %}[{{ x }}]{% endfor\r\n%}T", "{\"xs\":[1,2]}", "[1][2]T");
    expect_render("{% if a %}X{% else\r\n%}Z{% endif %}Y", "{\"a\":true}", "XY");
    expect_render("{% if name\r%}Y{% else %}N{% endif %}", "{\"name\":\"n\"}", "Y");
    expect_render("{{\n  name | upper\n}}", "{\"name\":\"n\"}", "N");
    expect_render("{{\tname\t}}", "{\"name\":\"n\"}", "n");
}

int main(void) {
    test_loop_variable_shadows_context();
    test_tag_whitespace();
    puts("template tags: ok");
    return 0;
}
