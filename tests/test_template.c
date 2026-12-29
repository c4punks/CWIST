#define _POSIX_C_SOURCE 200809L
#include <cwist/core/template/template.h>

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef CWIST_TEST_WRAP
static int fail_alloc;
void *__real_cwist_alloc(size_t size);
void *__wrap_cwist_alloc(size_t size) {
    if (fail_alloc > 0) {
        fail_alloc--;
        return NULL;
    }
    return __real_cwist_alloc(size);
}
#endif

static void write_text(const char *path, const char *text) {
    FILE *file = fopen(path, "wb");
    assert(file != NULL);
    assert(fwrite(text, 1, strlen(text), file) == strlen(text));
    assert(fclose(file) == 0);
}

static void assert_error(const cwist_template_error_t *error, cwist_template_error_code_t code,
                         size_t offset, const char *path, const char *tag) {
    assert(error->code == code);
    assert(error->byte_offset == offset);
    assert(strcmp(error->file_path, path) == 0);
    if (tag) {
        assert(error->tag_type != NULL && strcmp(error->tag_type, tag) == 0);
    } else {
        assert(error->tag_type == NULL);
    }
}

static void test_string_diagnostics(const cJSON *context) {
    const struct {
        const char *text;
        cwist_template_error_code_t code;
        size_t offset;
        const char *tag;
    } cases[] = {
        {NULL, CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT, 0, NULL},
        {"Hello {{ name", CWIST_TEMPLATE_ERROR_UNCLOSED_TAG, 6, "variable"},
        {"\xc3\xa9{{ name", CWIST_TEMPLATE_ERROR_UNCLOSED_TAG, 2, "variable"},
        {"Hello {% if name", CWIST_TEMPLATE_ERROR_UNCLOSED_TAG, 6, "if"},
        {"Hello {% for item", CWIST_TEMPLATE_ERROR_UNCLOSED_TAG, 6, "for"},
        {"Hello {% include", CWIST_TEMPLATE_ERROR_UNCLOSED_TAG, 6, "include"},
        {"Hello {% unknown", CWIST_TEMPLATE_ERROR_UNCLOSED_TAG, 6, "control"},
        {"Hello {% if name %}yes", CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK, 6, "if"},
        {"Hello {% for item in items %}yes", CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK, 6, "for"},
        {"{% if name %}{% endif", CWIST_TEMPLATE_ERROR_UNCLOSED_TAG, 13, "control"},
        {"{% for x in items %}{% endfor", CWIST_TEMPLATE_ERROR_UNCLOSED_TAG, 20, "control"},
        {"{% if name %}{{ bad{% endif %}", CWIST_TEMPLATE_ERROR_UNCLOSED_TAG, 13, "variable"},
        {"{% if absent %}{{ bad{% endif %}", CWIST_TEMPLATE_ERROR_UNCLOSED_TAG, 15, "variable"},
        {"{% for x in absent %}{{ bad{% endfor %}", CWIST_TEMPLATE_ERROR_UNCLOSED_TAG, 21,
         "variable"},
    };
    cwist_template_error_t error;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        assert(cwist_template_render_ex(cases[i].text, context, &error) == NULL);
        assert_error(&error, cases[i].code, cases[i].offset, "", cases[i].tag);
        assert(cwist_template_render(cases[i].text, context) == NULL);
    }

    memset(&error, 0xff, sizeof(error));
    cwist_sstring *rendered = cwist_template_render_ex("Hello {{ name }}", context, &error);
    assert(rendered != NULL && strcmp(rendered->data, "Hello world") == 0);
    assert_error(&error, CWIST_TEMPLATE_ERROR_NONE, 0, "", NULL);
    cwist_sstring_destroy(rendered);
    rendered = cwist_template_render_ex("plain text", NULL, NULL);
    assert(rendered != NULL && strcmp(rendered->data, "plain text") == 0);
    cwist_sstring_destroy(rendered);

    const struct {
        const char *text;
        const char *expected;
    } blocks[] = {
        {"{% if name %}yes{# {% endif %} {% if missing %} #}{% else %}no{% endif %}", "yes"},
        {"{% if absent %}no{% else %}{% if name %}yes{% endif %}{% endif %}", "yes"},
        {"{% for x in items %}{{ x }}{# {% endfor %} #}{% endfor %}", "1"},
        {"{% for x in items %}{% for y in items %}{{ y }}{% endfor %}{% endfor %}", "1"},
    };
    for (size_t i = 0; i < sizeof(blocks) / sizeof(blocks[0]); i++) {
        rendered = cwist_template_render_ex(blocks[i].text, context, &error);
        assert(rendered != NULL && strcmp(rendered->data, blocks[i].expected) == 0);
        assert_error(&error, CWIST_TEMPLATE_ERROR_NONE, 0, "", NULL);
        cwist_sstring_destroy(rendered);
    }

    /* The 33rd nested block fails at its opening, not at the start of its body. */
    char nested[2048] = "";
    for (int i = 0; i < 32; i++) strcat(nested, "{% if name %}");
    size_t opening = strlen(nested);
    strcat(nested, "{{ name }}");
    for (int i = 0; i < 32; i++) strcat(nested, "{% endif %}");
    rendered = cwist_template_render_ex(nested, context, &error);
    assert(rendered != NULL && strcmp(rendered->data, "world") == 0);
    cwist_sstring_destroy(rendered);
    memmove(nested + opening + 13, nested + opening, strlen(nested + opening) + 1);
    memcpy(nested + opening, "{% if name %}", 13);
    strcat(nested, "{% endif %}");
    assert(cwist_template_render_ex(nested, context, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_DEPTH, opening, "", "if");
}

static void join_path(char *out, size_t out_len, const char *dir, const char *name) {
    int n = snprintf(out, out_len, "%s/%s", dir, name);
    assert(n > 0 && (size_t)n < out_len);
}

static void assert_rendered(cwist_sstring *rendered, const char *expected) {
    assert(rendered != NULL && strcmp(rendered->data, expected) == 0);
    cwist_sstring_destroy(rendered);
}

static void test_autoescape_filters(cJSON *context) {
    assert(cJSON_AddStringToObject(context, "html", "<script>alert(1)</script>") != NULL);
    assert_rendered(cwist_template_render("{{ html }}", context),
                    "&lt;script&gt;alert(1)&lt;/script&gt;");
    assert_rendered(cwist_template_render("{{ html | safe }}", context),
                    "<script>alert(1)</script>");
    assert_rendered(cwist_template_render("{{ html | upper | e }}", context),
                    "&lt;SCRIPT&gt;ALERT(1)&lt;/SCRIPT&gt;");
    assert_rendered(cwist_template_render("{{ html | upper | safe }}", context),
                    "<SCRIPT>ALERT(1)</SCRIPT>");
    assert_rendered(cwist_template_render("{{ html | unknown }}", context),
                    "&lt;script&gt;alert(1)&lt;/script&gt;");
    assert_rendered(cwist_template_render("{{ html | e }}", context),
                    "&lt;script&gt;alert(1)&lt;/script&gt;");
}

static void test_include_root(const cJSON *context) {
    /* Confined includes report resolved paths, and /tmp is a symlink on
     * macOS, so compare against the resolved directory. */
    char made[] = "/tmp/cwist-template-root-XXXXXX";
    assert(mkdtemp(made) != NULL);
    char base[PATH_MAX];
    assert(realpath(made, base) != NULL);

    char root[PATH_MAX], partials[PATH_MAX], outside[PATH_MAX], evil[PATH_MAX];
    join_path(root, sizeof(root), base, "root");
    join_path(partials, sizeof(partials), root, "partials");
    join_path(outside, sizeof(outside), base, "outside");
    join_path(evil, sizeof(evil), base, "root-evil");
    assert(mkdir(root, 0700) == 0);
    assert(mkdir(partials, 0700) == 0);
    assert(mkdir(outside, 0700) == 0);
    assert(mkdir(evil, 0700) == 0);

    char nav[PATH_MAX], up[PATH_MAX], page[PATH_MAX], escape[PATH_MAX], secret[PATH_MAX];
    char evil_file[PATH_MAX], abs_in[PATH_MAX], abs_out[PATH_MAX], link[PATH_MAX];
    char via_link[PATH_MAX], nested[PATH_MAX], sibling[PATH_MAX], missing[PATH_MAX];
    join_path(nav, sizeof(nav), partials, "nav.html");
    join_path(up, sizeof(up), partials, "up.html");
    join_path(page, sizeof(page), root, "page.html");
    join_path(escape, sizeof(escape), root, "escape.html");
    join_path(secret, sizeof(secret), outside, "secret.html");
    join_path(evil_file, sizeof(evil_file), evil, "x.html");
    join_path(abs_in, sizeof(abs_in), root, "abs_in.html");
    join_path(abs_out, sizeof(abs_out), root, "abs_out.html");
    join_path(link, sizeof(link), root, "link.html");
    join_path(via_link, sizeof(via_link), root, "via_link.html");
    join_path(nested, sizeof(nested), root, "nested.html");
    join_path(sibling, sizeof(sibling), root, "sibling.html");
    join_path(missing, sizeof(missing), root, "missing.html");

    char text[PATH_MAX + 64];
    write_text(nav, "N{{ name }}");
    write_text(secret, "SECRET");
    write_text(evil_file, "EVIL");
    write_text(page, "P[{% include \"partials/nav.html\" %}]");
    write_text(escape, "x{% include \"../outside/secret.html\" %}");
    write_text(up, "u{% include \"../../outside/secret.html\" %}");
    write_text(nested, "{% include \"partials/up.html\" %}");
    write_text(sibling, "{% include \"../root-evil/x.html\" %}");
    write_text(missing, "{% include \"partials/none.html\" %}");
    assert(snprintf(text, sizeof(text), "{%% include \"%s\" %%}", nav) > 0);
    write_text(abs_in, text);
    assert(snprintf(text, sizeof(text), "{%% include \"%s\" %%}", secret) > 0);
    write_text(abs_out, text);
    assert(symlink(secret, link) == 0);
    write_text(via_link, "{% include \"link.html\" %}");

    cwist_template_error_t error;

    /* Includes inside the root render as usual. */
    assert_rendered(cwist_template_render_file_rooted(page, context, root, &error), "P[Nworld]");
    assert_error(&error, CWIST_TEMPLATE_ERROR_NONE, 0, "", NULL);
    assert_rendered(cwist_template_render_file_rooted(abs_in, context, root, &error), "Nworld");

    /* "..", absolute paths, symlinks and prefix-sharing siblings cannot leave it. */
    assert(cwist_template_render_file_rooted(escape, context, root, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_FORBIDDEN, 1, escape, "include");
    assert(cwist_template_render_file_rooted(abs_out, context, root, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_FORBIDDEN, 0, abs_out, "include");
    assert(cwist_template_render_file_rooted(via_link, context, root, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_FORBIDDEN, 0, via_link, "include");
    assert(cwist_template_render_file_rooted(sibling, context, root, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_FORBIDDEN, 0, sibling, "include");

    /* An escape deep in the include chain names the file that tried it. */
    char up_as_included[PATH_MAX];
    join_path(up_as_included, sizeof(up_as_included), root, "partials/up.html");
    assert(cwist_template_render_file_rooted(nested, context, root, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_FORBIDDEN, 1, up_as_included, "include");

    /* A missing file inside the root is still an I/O error. */
    assert(cwist_template_render_file_rooted(missing, context, root, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_IO, 0, missing, "include");

    /* In-memory templates resolve relative includes against the root. */
    assert_rendered(
        cwist_template_render_rooted("{% include \"partials/nav.html\" %}", context, root, &error),
        "Nworld");
    assert(cwist_template_render_rooted("ab{% include \"../outside/secret.html\" %}", context, root,
                                        &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_FORBIDDEN, 2, "", "include");

    /* The root must exist. */
    char no_root[PATH_MAX];
    join_path(no_root, sizeof(no_root), base, "absent");
    assert(cwist_template_render_rooted("x", context, no_root, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT, 0, "", NULL);
    assert(cwist_template_render_file_rooted(page, context, NULL, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT, 0, "", NULL);

    /* Without a root, behavior is unchanged: the escape is followed. */
    assert_rendered(cwist_template_render_file_ex(escape, context, &error), "xSECRET");
    assert_rendered(cwist_template_render_file(via_link, context), "SECRET");

    const char *files[] = {nav,     up,   page,     escape, secret,  evil_file, abs_in,
                           abs_out, link, via_link, nested, sibling, missing};
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) assert(unlink(files[i]) == 0);
    assert(rmdir(partials) == 0);
    assert(rmdir(root) == 0);
    assert(rmdir(outside) == 0);
    assert(rmdir(evil) == 0);
    assert(rmdir(base) == 0);
}

static void test_template_inheritance(void) {
    char dir[] = "/tmp/cwist-tmpl-inherit-XXXXXX";
    assert(mkdtemp(dir) != NULL);

    char base_path[PATH_MAX], parent_path[PATH_MAX], child_path[PATH_MAX];
    snprintf(base_path, sizeof(base_path), "%s/base.html", dir);
    snprintf(parent_path, sizeof(parent_path), "%s/parent.html", dir);
    snprintf(child_path, sizeof(child_path), "%s/child.html", dir);

    const char *long_name = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789LONG";
    char source[2048];
    snprintf(source, sizeof(source),
             "GRAND | {%% block title %%}Grand{%% endblock %%} | "
             "{%% block content %%}Base{%% endblock %%} | "
             "{%% block footer %%}Footer{%% endblock %%} | "
             "{%% block %s %%}Long Base{%% endblock %%}", long_name);
    write_text(base_path, source);
    write_text(parent_path,
               "{% extends \"base.html\" %}{% block title %}Parent Title{% endblock %}"
               "{% block footer %}Parent Footer{% endblock %}");
    snprintf(source, sizeof(source),
             "{%% extends \"parent.html\" %%}{%% block content %%}Child: {{ msg }}{%% endblock %%}"
             "{%% block %s %%}Long Child{%% endblock %%}", long_name);
    write_text(child_path, source);

    cJSON *ctx = cJSON_CreateObject();
    cJSON_AddStringToObject(ctx, "msg", "Hello Inherited");

    cwist_sstring *rendered = cwist_template_render_file(child_path, ctx);
    assert(rendered != NULL);
    assert(strcmp(rendered->data,
                  "GRAND | Parent Title | Child: Hello Inherited | Parent Footer | Long Child") == 0);
    cwist_sstring_destroy(rendered);

    cJSON_Delete(ctx);
    unlink(base_path);
    unlink(parent_path);
    unlink(child_path);
    rmdir(dir);
}

static void test_unclosed_child_block_is_an_error(void) {
    char dir[] = "/tmp/cwist-tmpl-broken-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    char base_path[PATH_MAX], child_path[PATH_MAX];
    snprintf(base_path, sizeof(base_path), "%s/base.html", dir);
    snprintf(child_path, sizeof(child_path), "%s/child.html", dir);
    write_text(base_path, "{% block content %}base{% endblock %}");
    write_text(child_path, "{% extends \"base.html\" %}{% block content %}broken");
    cwist_template_error_t error;
    assert(cwist_template_render_file_ex(child_path, NULL, &error) == NULL);
    assert(error.code == CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK);
    unlink(base_path);
    unlink(child_path);
    rmdir(dir);
}

static void test_unclosed_comment_is_an_error(void) {
    cwist_template_error_t error;
    cwist_sstring *out = cwist_template_render_ex("before {# unterminated", NULL, &error);
    assert(out == NULL);
    assert(error.code == CWIST_TEMPLATE_ERROR_UNCLOSED_TAG);
}

static void expect_render(const char *text, const char *json, const char *expected) {
    cJSON *context = cJSON_Parse(json);
    assert(context != NULL);
    cwist_template_error_t error;
    cwist_sstring *rendered = cwist_template_render_ex(text, context, &error);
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
    /* The loop variable shadows any context key with its exact name, an outer loop
     * variable included.  Lookups are case-sensitive. */
    expect_render("{% for user in users %}{{ user.name }},{% endfor %}",
                  "{\"user\":{\"name\":\"ADMIN\"},\"users\":[{\"name\":\"a\"},{\"name\":\"b\"}]}",
                  "a,b,");
    expect_render("{% for x in rows %}{% for x in x.cells %}{{ x }}{% endfor %};{% endfor %}",
                  "{\"rows\":[{\"cells\":[1,2]},{\"cells\":[3,4]}]}", "12;34;");
    expect_render("{% for item in items %}{{ item }}:{{ Item }},{% endfor %}",
                  "{\"Item\":\"OUTER\",\"items\":[\"a\",\"b\"]}", "a:OUTER,b:OUTER,");
    expect_render("{{ Name }}|{{ name }}|{{ NAME }}",
                  "{\"Name\":\"UPPER\",\"name\":\"lower\"}", "UPPER|lower|");
    /* The outer value is back after the loop. */
    expect_render("{% for user in users %}{{ user }}{% endfor %}{{ user }}",
                  "{\"user\":\"outer\",\"users\":[\"a\"]}", "aouter");
    /* Lexical scoping handles many iterations without deep-cloning context. */
    cJSON *big = cJSON_CreateObject();
    cJSON *items = cJSON_AddArrayToObject(big, "items");
    assert(big && items);
    for (int i = 0; i < 200; i++) {
        char k[32];
        snprintf(k, sizeof(k), "pad_%d", i);
        cJSON_AddStringToObject(big, k, "padding_value");
    }
    for (int i = 0; i < 500; i++) {
        cJSON_AddItemToArray(items, cJSON_CreateNumber(i));
    }
    cwist_sstring *rendered = cwist_template_render("{% for x in items %}{{ x }},{% endfor %}", big);
    assert(rendered && rendered->data && strlen(rendered->data) > 1000);
    cwist_sstring_destroy(rendered);
    cJSON_Delete(big);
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

static void test_override_origin_and_rooted_relpaths(void) {
    char made[] = "/tmp/cwist-tmpl-r8-XXXXXX";
    assert(mkdtemp(made) != NULL);
    char base[PATH_MAX];
    assert(realpath(made, base) != NULL);

    char views[PATH_MAX], layouts[PATH_MAX], pages[PATH_MAX], outside[PATH_MAX];
    join_path(views, sizeof(views), base, "views");
    join_path(layouts, sizeof(layouts), views, "layouts");
    join_path(pages, sizeof(pages), views, "pages");
    join_path(outside, sizeof(outside), base, "outside");
    assert(mkdir(views, 0700) == 0);
    assert(mkdir(layouts, 0700) == 0);
    assert(mkdir(pages, 0700) == 0);
    assert(mkdir(outside, 0700) == 0);

    char base_tpl[PATH_MAX], home_tpl[PATH_MAX], err_tpl[PATH_MAX];
    char widget_tpl[PATH_MAX], space_partial[PATH_MAX], space_base[PATH_MAX], space_child[PATH_MAX];
    char out_entry[PATH_MAX], out_bad[PATH_MAX], out_secret[PATH_MAX];
    char in_link[PATH_MAX], use_in_link[PATH_MAX], missing_rel[PATH_MAX];
    char unclosed_comment_child[PATH_MAX], unclosed_var_child[PATH_MAX], unclosed_tag_child[PATH_MAX];

    join_path(base_tpl, sizeof(base_tpl), layouts, "base.html");
    join_path(home_tpl, sizeof(home_tpl), pages, "home.html");
    join_path(err_tpl, sizeof(err_tpl), pages, "err_home.html");
    join_path(widget_tpl, sizeof(widget_tpl), pages, "widget.html");
    join_path(space_partial, sizeof(space_partial), pages, "my partial.html");
    join_path(space_base, sizeof(space_base), layouts, "my base.html");
    join_path(space_child, sizeof(space_child), pages, "space_child.html");
    join_path(out_entry, sizeof(out_entry), outside, "entry.html");
    join_path(out_bad, sizeof(out_bad), outside, "entry_bad.html");
    join_path(out_secret, sizeof(out_secret), outside, "secret.html");
    join_path(in_link, sizeof(in_link), pages, "widget_link.html");
    join_path(use_in_link, sizeof(use_in_link), pages, "use_in_link.html");
    join_path(missing_rel, sizeof(missing_rel), pages, "missing_rel.html");
    join_path(unclosed_comment_child, sizeof(unclosed_comment_child), pages, "uc_comment.html");
    join_path(unclosed_var_child, sizeof(unclosed_var_child), pages, "uc_var.html");
    join_path(unclosed_tag_child, sizeof(unclosed_tag_child), pages, "uc_tag.html");

    write_text(base_tpl, "BASE[{% block content %}default{% endblock %}]");
    write_text(widget_tpl, "WIDGET:{{ who }}");
    write_text(home_tpl,
               "{% extends \"../layouts/base.html\" %}"
               "{% block content %}{% include \"widget.html\" %}{% endblock %}");
    const char *err_src =
        "{% extends \"../layouts/base.html\" %}{% block content %}ok {{ broken{% endblock %}";
    write_text(err_tpl, err_src);

    /* Quoted paths containing spaces in both extends and include. */
    write_text(space_base, "SP[{% block body %}none{% endblock %}]");
    write_text(space_partial, "PART:{{ who }}");
    write_text(space_child,
               "{% extends '../layouts/my base.html' %}"
               "{% block body %}{% include \"my partial.html\" %}{% endblock %}");

    /* Top-level file outside include_root: allowed by template.h contract,
     * while its nested includes remain confined to views/. */
    write_text(out_secret, "TOP_SECRET");
    char out_entry_src[PATH_MAX + 64];
    assert(snprintf(out_entry_src, sizeof(out_entry_src),
                    "OUT({%% include \"%s\" %%})", widget_tpl) > 0);
    write_text(out_entry, out_entry_src);
    write_text(out_bad, "OUT({% include \"secret.html\" %})");

    /* Intra-root symlink pointing inside root works; missing intra-root path via '..' is IO. */
    assert(symlink(widget_tpl, in_link) == 0);
    write_text(use_in_link, "{% include \"widget_link.html\" %}");
    write_text(missing_rel, "{% include \"../layouts/no_such_file.html\" %}");

    /* Unclosed tags in child templates extending a parent. */
    write_text(unclosed_comment_child, "{% extends \"../layouts/base.html\" %}{# unclosed");
    write_text(unclosed_var_child, "{% extends \"../layouts/base.html\" %}{{ unclosed");
    write_text(unclosed_tag_child, "{% extends \"../layouts/base.html\" %}{% unclosed");

    cJSON *ctx = cJSON_CreateObject();
    assert(ctx != NULL);
    assert(cJSON_AddStringToObject(ctx, "who", "cwist") != NULL);

    cwist_template_error_t error;
    /* 1. Intra-root '..' extends + child-relative include inside overridden block. */
    assert_rendered(cwist_template_render_file_rooted(home_tpl, ctx, views, &error),
                    "BASE[WIDGET:cwist]");
    assert_error(&error, CWIST_TEMPLATE_ERROR_NONE, 0, "", NULL);

    /* 2. Error inside overridden block reports child file_path and exact child offset (no UB). */
    assert(cwist_template_render_file_rooted(err_tpl, ctx, views, &error) == NULL);
    const char *bad_pos = strstr(err_src, "{{ broken");
    assert(bad_pos != NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_UNCLOSED_TAG, (size_t)(bad_pos - err_src), err_tpl,
                 "variable");

    /* 3. Spaces in quoted extends/include paths. */
    assert_rendered(cwist_template_render_file_rooted(space_child, ctx, views, &error),
                    "SP[PART:cwist]");

    /* 4. Top-level file outside root opens as given; its includes are confined to root. */
    assert_rendered(cwist_template_render_file_rooted(out_entry, ctx, views, &error),
                    "OUT(WIDGET:cwist)");
    assert(cwist_template_render_file_rooted(out_bad, ctx, views, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_FORBIDDEN, 4, out_bad, "include");
    assert(cwist_template_render_file_rooted(NULL, ctx, views, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT, 0, "", NULL);

    /* 5. Intra-root symlink and intra-root missing '..' classification. */
    assert_rendered(cwist_template_render_file_rooted(use_in_link, ctx, views, &error),
                    "WIDGET:cwist");
    assert(cwist_template_render_file_rooted(missing_rel, ctx, views, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_IO, 0, missing_rel, "include");

    /* 6. Unclosed tags in extract_child_blocks() fail cleanly instead of truncating silently. */
    assert(cwist_template_render_file_ex(unclosed_comment_child, ctx, &error) == NULL);
    assert(error.code == CWIST_TEMPLATE_ERROR_UNCLOSED_TAG);
    assert(cwist_template_render_file_ex(unclosed_var_child, ctx, &error) == NULL);
    assert(error.code == CWIST_TEMPLATE_ERROR_UNCLOSED_TAG);
    assert(cwist_template_render_file_ex(unclosed_tag_child, ctx, &error) == NULL);
    assert(error.code == CWIST_TEMPLATE_ERROR_UNCLOSED_TAG);

    /* 7. Unknown tags fail cleanly rather than being silently dropped. */
    assert(cwist_template_render_ex("a{% unknown %}b", ctx, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT, 1, "", "control");
    assert(cwist_template_render_ex("{% if who %}yes{% bogus other %}no{% endif %}", ctx, &error) ==
           NULL);
    assert(error.code == CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
    assert(cwist_template_render_ex("{% if missing %}{% unknown %}{% endif %}", ctx, &error) ==
           NULL);
    assert(error.code == CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);

    cJSON_Delete(ctx);
    const char *files[] = {base_tpl,
                           home_tpl,
                           err_tpl,
                           widget_tpl,
                           space_partial,
                           space_base,
                           space_child,
                           out_entry,
                           out_bad,
                           out_secret,
                           in_link,
                           use_in_link,
                           missing_rel,
                           unclosed_comment_child,
                           unclosed_var_child,
                           unclosed_tag_child};
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) assert(unlink(files[i]) == 0);
    assert(rmdir(layouts) == 0);
    assert(rmdir(pages) == 0);
    assert(rmdir(views) == 0);
    assert(rmdir(outside) == 0);
    assert(rmdir(base) == 0);
}

static void test_elif_and_expressions(void) {
    /* Basic if / elif / else chains */
    const char *grade_tpl =
        "{% if score >= 90 %}A"
        "{% elif score >= 80 %}B"
        "{% elif score >= 70 %}C"
        "{% else %}F{% endif %}";
    expect_render(grade_tpl, "{\"score\":95}", "A");
    expect_render(grade_tpl, "{\"score\":85}", "B");
    expect_render(grade_tpl, "{\"score\":70}", "C");
    expect_render(grade_tpl, "{\"score\":50}", "F");

    /* Comparisons: strings, numbers (incl. negative/float), booleans, vars */
    expect_render("{% if role == \"admin\" %}ok{% else %}no{% endif %}",
                  "{\"role\":\"admin\"}", "ok");
    expect_render("{% if role == 'super user' %}ok{% else %}no{% endif %}",
                  "{\"role\":\"super user\"}", "ok");
    expect_render("{% if role != \"guest\" %}ok{% else %}no{% endif %}",
                  "{\"role\":\"admin\"}", "ok");
    expect_render("{% if temp < -5.5 %}cold{% elif temp <= 0 %}freezing{% else %}warm{% endif %}",
                  "{\"temp\":-10}", "cold");
    expect_render("{% if temp < -5.5 %}cold{% elif temp <= 0 %}freezing{% else %}warm{% endif %}",
                  "{\"temp\":0}", "freezing");
    expect_render("{% if a > b %}gt{% elif a == b %}eq{% else %}lt{% endif %}",
                  "{\"a\":7,\"b\":7}", "eq");
    expect_render("{% if a > b %}gt{% elif a == b %}eq{% else %}lt{% endif %}",
                  "{\"a\":9,\"b\":7}", "gt");
    expect_render("{% if flag == true %}T{% endif %}{% if other == false %}F{% endif %}",
                  "{\"flag\":true,\"other\":false}", "TF");

    /* Boolean operators: and, or, not, parentheses, precedence */
    expect_render("{% if a == 1 and b == 2 %}yes{% else %}no{% endif %}",
                  "{\"a\":1,\"b\":2}", "yes");
    expect_render("{% if a == 1 and b == 3 %}yes{% else %}no{% endif %}",
                  "{\"a\":1,\"b\":2}", "no");
    expect_render("{% if a == 9 or b == 2 %}yes{% else %}no{% endif %}",
                  "{\"a\":1,\"b\":2}", "yes");
    expect_render("{% if a == 1 or b == 9 and c == 9 %}yes{% else %}no{% endif %}",
                  "{\"a\":1,\"b\":2,\"c\":3}", "yes");
    expect_render("{% if (a == 1 or b == 9) and c == 9 %}yes{% else %}no{% endif %}",
                  "{\"a\":1,\"b\":2,\"c\":3}", "no");
    expect_render("{% if not disabled and level >= 2 %}go{% endif %}",
                  "{\"disabled\":false,\"level\":3}", "go");

    /* Error cases: stray elif, elif after else, empty/broken expressions */
    cwist_template_error_t error;
    assert(cwist_template_render_ex("{% elif a %}x{% endif %}", NULL, &error) == NULL);
    assert(error.code == CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK);
    assert(cwist_template_render_ex("{% if a %}1{% else %}2{% elif b %}3{% endif %}", NULL,
                                    &error) == NULL);
    assert(error.code == CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK);
    assert(cwist_template_render_ex("{% if %}1{% endif %}", NULL, &error) == NULL);
    assert(error.code == CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
    assert(cwist_template_render_ex("{% if a == %}1{% endif %}", NULL, &error) == NULL);
    assert(error.code == CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
}

static void test_loop_metadata(void) {
    expect_render(
        "{% for x in items %}"
        "{{ loop.index }}/{{ loop.index0 }}/{{ loop.length }}:{{ x }}"
        "{% if loop.first %}[F]{% endif %}"
        "{% if loop.last %}[L]{% else %},{% endif %}"
        "{% endfor %}",
        "{\"items\":[\"a\",\"b\",\"c\"]}",
        "1/0/3:a[F],2/1/3:b,3/2/3:c[L]");

    /* Single-element array: both loop.first and loop.last are true */
    expect_render(
        "{% for x in items %}{% if loop.first and loop.last %}{{ x }}!{% endif %}{% endfor %}",
        "{\"items\":[\"only\"]}", "only!");

    /* Nested loops preserve and restore outer loop metadata */
    expect_render(
        "{% for row in rows %}"
        "{{ loop.index }}("
        "{% for cell in row %}{{ loop.index0 }}:{{ cell }}{% if not loop.last %},{% endif %}{% endfor %}"
        "){{ loop.last }};"
        "{% endfor %}",
        "{\"rows\":[[10,20],[30]]}",
        "1(0:10,1:20)false;2(0:30)true;");
}

static void test_block_super(void) {
    char dir[] = "/tmp/cwist-tmpl-super-XXXXXX";
    assert(mkdtemp(dir) != NULL);

    char base_path[PATH_MAX], mid_path[PATH_MAX], child_path[PATH_MAX];
    snprintf(base_path, sizeof(base_path), "%s/base.html", dir);
    snprintf(mid_path, sizeof(mid_path), "%s/mid.html", dir);
    snprintf(child_path, sizeof(child_path), "%s/child.html", dir);

    write_text(base_path,
               "{% block head %}<link href=\"base.css\">{{ title }}{% endblock %}|"
               "{% block body %}BaseBody{% endblock %}");
    write_text(mid_path,
               "{% extends \"base.html\" %}"
               "{% block head %}{{ block.super }}<link href=\"mid.css\">{% endblock %}"
               "{% block body %}[{{ block.super }}|Mid]{% endblock %}");
    write_text(child_path,
               "{% extends \"mid.html\" %}"
               "{% block head %}{{ block.super }}<link href=\"child.css\">{% endblock %}"
               "{% block body %}<{{ block.super }}|Child>{% endblock %}");

    cJSON *ctx = cJSON_CreateObject();
    cJSON_AddStringToObject(ctx, "title", "<Hi>");

    cwist_sstring *rendered = cwist_template_render_file(child_path, ctx);
    assert(rendered != NULL);
    assert(strcmp(rendered->data,
                  "<link href=\"base.css\">&lt;Hi&gt;<link href=\"mid.css\"><link href=\"child.css\">|"
                  "<[BaseBody|Mid]|Child>") == 0);
    cwist_sstring_destroy(rendered);

    /* #1896: filtered block.super must not double-escape parent HTML, and
     * nested {% block %} overrides inside an overridden block must work. */
    char filt_path[PATH_MAX], nest_base[PATH_MAX], nest_child[PATH_MAX];
    snprintf(filt_path, sizeof(filt_path), "%s/filt.html", dir);
    snprintf(nest_base, sizeof(nest_base), "%s/nest_base.html", dir);
    snprintf(nest_child, sizeof(nest_child), "%s/nest_child.html", dir);

    write_text(filt_path,
               "{% extends \"base.html\" %}"
               "{% block head %}{{ block.super | upper }}{% endblock %}");
    rendered = cwist_template_render_file(filt_path, ctx);
    assert(rendered != NULL);
    assert(strcmp(rendered->data,
                  "<LINK HREF=\"BASE.CSS\">&LT;HI&GT;|BaseBody") == 0);
    cwist_sstring_destroy(rendered);

    write_text(nest_base,
               "{% block outer %}O({% block inner %}base-inner{% endblock %}){% endblock %}");
    write_text(nest_child,
               "{% extends \"nest_base.html\" %}"
               "{% block outer %}[{{ block.super }}]{% if false %}{% block inner %}child-inner{% endblock %}{% endif %}{% endblock %}");
    rendered = cwist_template_render_file(nest_child, ctx);
    assert(rendered != NULL);
    assert(strcmp(rendered->data, "[O(child-inner)]") == 0);
    cwist_sstring_destroy(rendered);

    cJSON_Delete(ctx);
    assert(unlink(filt_path) == 0);
    assert(unlink(nest_base) == 0);
    assert(unlink(nest_child) == 0);
    assert(unlink(base_path) == 0);
    assert(unlink(mid_path) == 0);
    assert(unlink(child_path) == 0);
    assert(rmdir(dir) == 0);
}

static void test_raw_block(void) {
    expect_render("before{% raw %}{{ name }} {% if x %}{% endif %}{# c #}{% endraw %}after",
                  "{\"name\":\"world\"}",
                  "before{{ name }} {% if x %}{% endif %}{# c #}after");
    expect_render("{% raw %}{% endraw %}ok", "{}", "ok");
    /* Raw inside taken and untaken if branches and inside for loops */
    expect_render("{% if ok %}{% raw %}{% endif %}{{ broken{% endraw %}{% endif %}!",
                  "{\"ok\":true}", "{% endif %}{{ broken!");
    expect_render("{% if ok %}{% raw %}{% endif %}{{ broken{% endraw %}{% else %}fallback{% endif %}",
                  "{\"ok\":false}", "fallback");
    expect_render("{% for x in xs %}{% raw %}{{ x }}{% endraw %}:{{ x }};{% endfor %}",
                  "{\"xs\":[1,2]}", "{{ x }}:1;{{ x }}:2;");

    cwist_template_error_t error;
    assert(cwist_template_render_ex("{% raw %}unclosed {{ x }}", NULL, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK, 0, "", "raw");
    assert(cwist_template_render_ex("x{% endraw %}y", NULL, &error) == NULL);
    assert(error.code == CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK);
    assert(cwist_template_render_ex("{% raw extra %}{% endraw %}", NULL, &error) == NULL);
    assert(error.code == CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
}

static void test_nested_block_super_and_extends_hardening(void) {
    char dir[] = "/tmp/cwist-tmpl-r10-XXXXXX";
    assert(mkdtemp(dir) != NULL);

    char base_path[PATH_MAX], layout_path[PATH_MAX], child_path[PATH_MAX], unov_path[PATH_MAX];
    snprintf(base_path, sizeof(base_path), "%s/base.html", dir);
    snprintf(layout_path, sizeof(layout_path), "%s/layout.html", dir);
    snprintf(child_path, sizeof(child_path), "%s/child.html", dir);
    snprintf(unov_path, sizeof(unov_path), "%s/unoverridden.html", dir);

    /* #1925-2a: 3-level inheritance with nested block + block.super must not
     * duplicate layout's body or recurse infinitely into base's page. */
    write_text(base_path,
               "{% block page %}BASE_PAGE{% block body %}BASE_BODY{% endblock %}{% endblock %}");
    write_text(layout_path,
               "{% extends \"base.html\" %}"
               "{% block page %}LAYOUT_PAGE[{% block body %}LAYOUT_BODY({{ block.super }}){% endblock %}]{% endblock %}");
    write_text(child_path,
               "{% extends \"layout.html\" %}"
               "{% block body %}CHILD_BODY({{ block.super }}){% endblock %}");

    cJSON *ctx = cJSON_CreateObject();
    cwist_template_error_t error;
    cwist_sstring *rendered = cwist_template_render_file_ex(child_path, ctx, &error);
    assert(rendered != NULL);
    assert(strcmp(rendered->data, "LAYOUT_PAGE[CHILD_BODY(LAYOUT_BODY())]") == 0);
    cwist_sstring_destroy(rendered);

    /* #1925-2b: unoverridden nested block inside an overridden outer block must
     * not inherit the outer block's super_ctx and recurse. */
    write_text(unov_path,
               "{% extends \"base.html\" %}"
               "{% block page %}L[{% block inner %}{{ block.super }}{% endblock %}]{% endblock %}");
    rendered = cwist_template_render_file_ex(unov_path, ctx, &error);
    assert(rendered != NULL);
    assert(strcmp(rendered->data, "L[]") == 0);
    cwist_sstring_destroy(rendered);

    /* #1925-2c: leading non-extends tag between 256 and 511 bytes must succeed. */
    char long_tag[400];
    strcpy(long_tag, "{% if ");
    memset(long_tag + 6, ' ', 300);
    strcpy(long_tag + 306, "true %}ok{% endif %}");
    rendered = cwist_template_render_ex(long_tag, ctx, &error);
    assert(rendered != NULL && strcmp(rendered->data, "ok") == 0);
    cwist_sstring_destroy(rendered);

    /* Stray {% extends %} after literal or comment must report an error. */
    assert(cwist_template_render_ex("hello {% extends \"base.html\" %}", ctx, &error) == NULL);
    assert(error.code == CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);
    assert(cwist_template_render_ex("{# c #}{% extends \"base.html\" %}", ctx, &error) == NULL);
    assert(error.code == CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT);

    cJSON_Delete(ctx);
    assert(unlink(unov_path) == 0);
    assert(unlink(child_path) == 0);
    assert(unlink(layout_path) == 0);
    assert(unlink(base_path) == 0);
    assert(rmdir(dir) == 0);
}

/* A delimiter inside a quoted literal is text, not the end of the tag. */
static void test_quoted_tag_delimiters(void) {
    cJSON *ctx = cJSON_Parse("{\"open\":\"%}\",\"it's\":\"key\",\"n\":1}");
    assert(ctx != NULL);
    const struct {
        const char *text;
        const char *want;
    } cases[] = {
        {"[{{ missing|default(\"a}}b\") }}]", "[a}}b]"},
        {"[{{ missing|default('a}}b')|upper }}]", "[A}}B]"},
        {"{% if open == \"%}\" %}yes{% else %}no{% endif %}", "yes"},
        {"{% if n == 2 %}a{% elif open == '%}' %}b{% else %}c{% endif %}", "b"},
        {"{% if open == \"\\\"%}\" %}yes{% else %}no{% endif %}", "no"},
        /* The same literals inside a block body that is scanned, not rendered. */
        {"{% if n %}{{ missing|default(\"}}{% endif %}\") }}{% endif %}.", "}}{% endif %}."},
        {"{% if n == 2 %}{% if open == '%}{% endif %}' %}x{% endif %}{% endif %}.", "."},
        {"{% block b %}{{ missing|default(\"}}{% endblock %}\") }}{% endblock %}.",
         "}}{% endblock %}."},
        /* A quote that does not start a literal still leaves the tag alone. */
        {"{{ it's }} and {{ it's }}", "key and key"},
        {"{{ n }}'{{ n }}'", "1'1'"},
        /* Quotes count only where the tag's own grammar reads a literal. */
        {"{% if not\"!\" %}N{% else %}Y{% endif %}<a title=\"x\">", "Y<a title=\"x\">"},
        {"{% if not\"%}\" %}N{% else %}Y{% endif %}", "Y"},
        {"<p>{{ item.\"name }}</p><a href=\"/x\">go</a>", "<p></p><a href=\"/x\">go</a>"},
        {"{% if n == 2 %}{% include \"dir\\\" %}{% endif %}<a title=\"x\">{% if n %}y{% endif %}",
         "<a title=\"x\">y"},
        {"{% if n == 2 %}{% include \"a%}b\" %}{% endif %}.", "."},
        {"{% if n == 2 %}{% include%} \"x%}{%endif%}\"{% if n %}y{% endif %}", "\"y"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        cwist_template_error_t error;
        cwist_sstring *out = cwist_template_render_ex(cases[i].text, ctx, &error);
        if (!out || strcmp(out->data, cases[i].want) != 0) {
            fprintf(stderr, "case %zu: %s\n  want: %s\n  got:  %s (error %d)\n", i, cases[i].text,
                    cases[i].want, out ? out->data : "(null)", (int)error.code);
        }
        assert(out != NULL && strcmp(out->data, cases[i].want) == 0);
        cwist_sstring_destroy(out);
    }

    /* An unterminated literal does not hide the end of its own tag. */
    cwist_template_error_t error;
    assert(cwist_template_render_ex("{% if open == \"x %}yes{% endif %}", ctx, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT, 0, "", "if");

    /* Unterminated literals must not rescan the rest of the template per tag:
     * quadratic work on this input takes minutes. */
    static const char tag[] = "{% if \\\" %}{% endif %}";
    const size_t copies = 200000;
    char *big = malloc(copies * (sizeof(tag) - 1) + 64);
    assert(big != NULL);
    char *w = big + sprintf(big, "{%% if n == 2 %%}");
    for (size_t i = 0; i < copies; i++, w += sizeof(tag) - 1) memcpy(w, tag, sizeof(tag) - 1);
    strcpy(w, "{% endif %}.");
    cwist_sstring *out = cwist_template_render_ex(big, ctx, &error);
    assert(out != NULL && strcmp(out->data, ".") == 0);
    cwist_sstring_destroy(out);
    free(big);
    cJSON_Delete(ctx);
}

/* #1979: an array or object with members is not an empty value, and a filter
 * that leaves it alone does not hide it from length. */
static void test_default_on_containers(void) {
    static const char json[] = "{\"items\":[1,2,3],\"user\":{\"name\":\"a\"},\"none\":[],"
                               "\"blank\":{},\"nil\":null,\"zero\":0,\"empty\":\"\"}";
    expect_render("[{{ items|default(\"x\") }}]", json, "[]");
    expect_render("[{{ user|default(\"x\") }}]", json, "[]");
    expect_render("{{ items|default(\"none\")|length }}", json, "3");
    expect_render("{{ user|default(\"none\")|length }}", json, "1");
    expect_render("{{ items|safe|length }}", json, "3");
    expect_render("{{ items|length|default(\"x\") }}", json, "3");

    /* Empty, null and missing values still take the fallback. */
    expect_render("{{ none|default(\"x\") }}", json, "x");
    expect_render("{{ blank|default(\"x\") }}", json, "x");
    expect_render("{{ nil|default(\"x\") }}", json, "x");
    expect_render("{{ empty|default(\"x\") }}", json, "x");
    expect_render("{{ missing|default(\"x\") }}", json, "x");
    expect_render("{{ none|default(\"four\")|length }}", json, "4");
    expect_render("{{ missing|length }}{{ none|length }}", json, "00");
    expect_render("{{ zero|default(\"x\") }}", json, "0");
}

static void test_block_nesting_validation(void) {
    cJSON *ctx = cJSON_Parse("{\"name\":\"world\",\"absent\":false,\"items\":[1],\"empty\":[]}");
    assert(ctx != NULL);

    /* Unclosed, mismatched, or invalid inner blocks inside skipped branches
     * or empty loops must fail instead of misbinding outer terminators. */
    const char *bad_cases[] = {
        "{% if absent %}{% for x in items %}a{% endif %}",
        "{% if absent %}{% block body %}a{% endif %}",
        "{% if absent %}{% for x in items %}{% else %}fallback{% endif %}",
        "{% if absent %}{% block body %}{% else %}fallback{% endif %}",
        "{% if absent %}{% if name %}a{% else %}b{% else %}c{% endif %}{% endif %}",
        "{% if absent %}{% if name %}a{% else %}b{% elif name %}c{% endif %}{% endif %}",
        "{% if name %}taken{% elif absent %}{% for x in items %}{% endif %}",
        "{% if name %}taken{% else %}{% for x in items %}bad{% endif %}",
        "{% for x in empty %}{% if name %}a{% endfor %}",
        "{% for x in empty %}{% block body %}a{% endfor %}",
        "{% for x in empty %}{% if name %}a{% else %}b{% elif name %}c{% endif %}{% endfor %}",
    };
    cwist_template_error_t error;
    for (size_t i = 0; i < sizeof(bad_cases) / sizeof(bad_cases[0]); i++) {
        assert(cwist_template_render_ex(bad_cases[i], ctx, &error) == NULL);
        assert(error.code == CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK);
    }

    /* Overridden base blocks and unused child blocks still validate nesting. */
    char dir[] = "/tmp/cwist-tmpl-nest-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    char base_path[PATH_MAX], child_path[PATH_MAX];
    join_path(base_path, sizeof(base_path), dir, "base.html");
    join_path(child_path, sizeof(child_path), dir, "child.html");
    write_text(base_path, "{% block page %}{% if name %}hi{% endblock %}");
    write_text(child_path, "{% extends \"base.html\" %}{% block page %}ok{% endblock %}");
    assert(cwist_template_render_file_ex(child_path, ctx, &error) == NULL);
    assert(error.code == CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK);

    write_text(base_path, "{% block page %}base{% endblock %}");
    write_text(child_path,
               "{% extends \"base.html\" %}{% block unused %}{% for x in items %}x{% endblock %}");
    assert(cwist_template_render_file_ex(child_path, ctx, &error) == NULL);
    assert(error.code == CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK);
    assert(unlink(child_path) == 0);
    assert(unlink(base_path) == 0);
    assert(rmdir(dir) == 0);

    /* Valid cross-nested and raw-wrapped tags in skipped branches succeed. */
    const struct {
        const char *text;
        const char *want;
    } good_cases[] = {
        {"{% if absent %}{% for x in items %}{% if x %}1{% else %}2{% endif %}{% endfor %}"
         "{% else %}ok{% endif %}",
         "ok"},
        {"{% for x in empty %}{% if name %}1{% elif name %}2{% else %}3{% endif %}{% endfor %}done",
         "done"},
        {"{% if absent %}{% raw %}{% if unclosed %}{% for bad %}{% endraw %}{% endif %}ok", "ok"},
    };
    for (size_t i = 0; i < sizeof(good_cases) / sizeof(good_cases[0]); i++) {
        assert_rendered(cwist_template_render_ex(good_cases[i].text, ctx, &error),
                        good_cases[i].want);
        assert_error(&error, CWIST_TEMPLATE_ERROR_NONE, 0, "", NULL);
    }

    /* Deeply nested mixed blocks (> inline stack capacity) grow cleanly and still catch errors. */
    char deep[4096] = "{% if absent %}";
    for (int i = 0; i < 20; i++) {
        strcat(deep, (i % 3 == 0) ? "{% if name %}" : (i % 3 == 1) ? "{% for x in items %}"
                                                                    : "{% block b %}");
    }
    for (int i = 19; i >= 0; i--) {
        strcat(deep, (i % 3 == 0) ? "{% endif %}" : (i % 3 == 1) ? "{% endfor %}"
                                                                 : "{% endblock %}");
    }
    strcat(deep, "{% endif %}ok");
    assert_rendered(cwist_template_render_ex(deep, ctx, &error), "ok");

    /* Truncating one inner closing tag makes deep nesting fail cleanly. */
    char deep_bad[4096] = "{% if absent %}";
    for (int i = 0; i < 20; i++) strcat(deep_bad, "{% if name %}");
    for (int i = 0; i < 19; i++) strcat(deep_bad, "{% endif %}");
    assert(cwist_template_render_ex(deep_bad, ctx, &error) == NULL);
    assert(error.code == CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK);

#ifdef CWIST_TEST_WRAP
    /* OOM at any allocation point returns NO_MEMORY without leaking. */
    for (int alloc_n = 1; alloc_n <= 6; alloc_n++) {
        fail_alloc = alloc_n;
        cwist_sstring *oom = cwist_template_render_ex(deep, ctx, &error);
        fail_alloc = 0;
        if (oom) {
            cwist_sstring_destroy(oom);
        } else {
            assert(error.code == CWIST_TEMPLATE_ERROR_NO_MEMORY);
        }
    }
#endif

    cJSON_Delete(ctx);
}

static void test_include_does_not_leak_blocks(void) {
    char template_dir[] = "/tmp/cwist-tmpl-inc-blk-XXXXXX";
    char *dir = mkdtemp(template_dir);
    assert(dir != NULL);

    char base[PATH_MAX], page[PATH_MAX], card[PATH_MAX];
    char widget_base[PATH_MAX], widget[PATH_MAX];
    join_path(base, sizeof(base), dir, "base.html");
    join_path(page, sizeof(page), dir, "page.html");
    join_path(card, sizeof(card), dir, "card.html");
    join_path(widget_base, sizeof(widget_base), dir, "widget_base.html");
    join_path(widget, sizeof(widget), dir, "widget.html");

    /* Case 1: included file defines a block with the same name as the caller's
     * active override; must render card's own block without depth recursion. */
    write_text(card, "[{% block content %}card{% endblock %}]");
    write_text(base, "<{% block title %}base{% endblock %}>{% block content %}empty{% endblock %}"
                     "{% include \"widget.html\" %}");
    write_text(widget_base, "({% block title %}wb{% endblock %})");
    write_text(widget, "{% extends \"widget_base.html\" %}{% block title %}widget{% endblock %}");
    write_text(page, "{% extends \"base.html\" %}"
                     "{% block title %}page{% endblock %}"
                     "{% block content %}{% include \"card.html\" %}{% endblock %}");

    cwist_template_error_t error;
    cwist_sstring *out = cwist_template_render_file_ex(page, NULL, &error);
    assert_rendered(out, "<page>[card](widget)");
    assert(error.code == CWIST_TEMPLATE_ERROR_NONE);

    assert(unlink(base) == 0);
    assert(unlink(page) == 0);
    assert(unlink(card) == 0);
    assert(unlink(widget_base) == 0);
    assert(unlink(widget) == 0);
    assert(rmdir(dir) == 0);
}

int main(void) {
    test_loop_variable_shadows_context();
    test_default_on_containers();
    test_tag_whitespace();
    cJSON *context = cJSON_CreateObject();
    assert(context != NULL);
    assert(cJSON_AddStringToObject(context, "name", "world") != NULL);
    assert(cJSON_AddItemToObject(context, "items", cJSON_CreateArray()));
    assert(cJSON_AddItemToArray(cJSON_GetObjectItem(context, "items"), cJSON_CreateNumber(1)));
    test_string_diagnostics(context);
    test_autoescape_filters(context);
    test_include_root(context);

    cwist_sstring *rendered = cwist_template_render("Hello {{ name }}", context);
    assert(rendered != NULL && strcmp(rendered->data, "Hello world") == 0);
    cwist_sstring_destroy(rendered);

    assert(cwist_template_render("Hello {{ name", context) == NULL);
    assert(cwist_template_render("Hello {% if name", context) == NULL);

    rendered = cwist_template_render("{{ }}", context);
    assert(rendered != NULL && (!rendered->data || strcmp(rendered->data, "") == 0));
    cwist_sstring_destroy(rendered);

    rendered = cwist_template_render("{{ name| }}", context);
    assert(rendered != NULL && strcmp(rendered->data, "world") == 0);
    cwist_sstring_destroy(rendered);

    rendered = cwist_template_render("{{ |upper }}", context);
    assert(rendered != NULL && (!rendered->data || strcmp(rendered->data, "") == 0));
    cwist_sstring_destroy(rendered);

    char long_text[1201], escaped_text[601];
    memset(long_text, 'a', 1200);
    memset(escaped_text, '<', 600);
    long_text[1200] = escaped_text[600] = '\0';
    assert(cJSON_AddStringToObject(context, "long_text", long_text) != NULL);
    assert(cJSON_AddStringToObject(context, "escaped_text", escaped_text) != NULL);
    rendered = cwist_template_render("{{ long_text|upper }}", context);
    assert(rendered != NULL && rendered->size == 1200);
    for (size_t i = 0; i < 1200; i++) assert(rendered->data[i] == 'A');
    cwist_sstring_destroy(rendered);
    rendered = cwist_template_render("{{ escaped_text|escape }}", context);
    assert(rendered != NULL && rendered->size == 2400);
    for (size_t i = 0; i < 2400; i++) assert(rendered->data[i] == "&lt;"[i % 4]);
    cwist_sstring_destroy(rendered);

    char directory[] = "/tmp/cwist-template-XXXXXX";
    assert(mkdtemp(directory) != NULL);
    char partial[PATH_MAX];
    char first[PATH_MAX];
    char second[PATH_MAX];
    char missing[PATH_MAX];
    assert(snprintf(partial, sizeof(partial), "%s/partial.html", directory) > 0);
    assert(snprintf(first, sizeof(first), "%s/first.html", directory) > 0);
    assert(snprintf(second, sizeof(second), "%s/second.html", directory) > 0);
    assert(snprintf(missing, sizeof(missing), "%s/missing.html", directory) > 0);

    write_text(partial, "Included {{ name }}");
    rendered = cwist_template_render_file(partial, context);
    assert(rendered != NULL && strcmp(rendered->data, "Included world") == 0);
    cwist_sstring_destroy(rendered);

    char include_partial[PATH_MAX + 32];
    assert(snprintf(include_partial, sizeof(include_partial), "{%% include \"%s\" %%}", partial) >
           0);
    char single_quoted[PATH_MAX + 32];
    assert(snprintf(single_quoted, sizeof(single_quoted), "{%% include '%s' %%}", partial) > 0);
    rendered = cwist_template_render(single_quoted, context);
    assert(rendered != NULL && strcmp(rendered->data, "Included world") == 0);
    cwist_sstring_destroy(rendered);
    char include_first[PATH_MAX + 32];
    char include_second[PATH_MAX + 32];
    assert(snprintf(include_first, sizeof(include_first), "{%% include \"%s\" %%}", first) > 0);
    assert(snprintf(include_second, sizeof(include_second), "{%% include \"%s\" %%}", second) > 0);
    rendered = cwist_template_render(include_partial, context);
    assert(rendered != NULL && strcmp(rendered->data, "Included world") == 0);
    cwist_sstring_destroy(rendered);

    char recursive[PATH_MAX + 32];
    assert(snprintf(recursive, sizeof(recursive), "{%% include \"%s\" %%}", first) > 0);
    write_text(first, recursive);
    rendered = cwist_template_render_file(first, context);
    assert(rendered == NULL);

    cwist_template_error_t error;
    assert(cwist_template_render_file_ex(first, context, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_DEPTH, 0, first, "include");

    /* The innermost path is copied before its include buffers are freed. */
    write_text(first, include_second);
    write_text(second, include_partial);
    write_text(partial, "child: {{ name");
    assert(cwist_template_render_file_ex(first, context, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_UNCLOSED_TAG, 7, partial, "variable");
    assert(cwist_template_render_ex(include_first, context, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_UNCLOSED_TAG, 7, partial, "variable");
    write_text(partial, "child: {% if name %}missing terminator");
    assert(cwist_template_render_file_ex(first, context, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK, 7, partial, "if");

    /* Include read failures identify the including source and its tag offset. */
    char include_missing[PATH_MAX + 64];
    assert(snprintf(include_missing, sizeof(include_missing), "child: {%% include \"%s\" %%}",
                    missing) > 0);
    write_text(second, include_missing);
    assert(cwist_template_render_file_ex(first, context, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_IO, 7, second, "include");
    assert(cwist_template_render_ex(include_missing, context, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_IO, 7, "", "include");
    assert(cwist_template_render_file_ex(missing, context, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_IO, 0, missing, NULL);
    assert(cwist_template_render_file_ex(NULL, context, &error) == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT, 0, "", NULL);

    /* Every selected control branch must propagate a failed include. */
    const char *blocks[] = {
        "{%% if name %%}%s{%% endif %%}",
        "{%% if absent %%}unused{%% else %%}%s{%% endif %%}",
        "{%% for x in items %%}%s{%% endfor %%}",
    };
    for (size_t i = 0; i < sizeof(blocks) / sizeof(blocks[0]); i++) {
        char block[PATH_MAX + 256];
        assert(snprintf(block, sizeof(block), blocks[i], include_missing) > 0);
        const char *tag = strstr(block, "{% include");
        assert(tag != NULL);
        assert(cwist_template_render_ex(block, context, &error) == NULL);
        assert_error(&error, CWIST_TEMPLATE_ERROR_IO, (size_t)(tag - block), "", "include");
        assert(cwist_template_render(block, context) == NULL);
    }

    write_text(partial, "Included {{ name }}");
    rendered = cwist_template_render_file_ex(partial, context, &error);
    assert(rendered != NULL && strcmp(rendered->data, "Included world") == 0);
    assert_error(&error, CWIST_TEMPLATE_ERROR_NONE, 0, "", NULL);
    cwist_sstring_destroy(rendered);
    rendered = cwist_template_render_file_ex(partial, context, NULL);
    assert(rendered != NULL && strcmp(rendered->data, "Included world") == 0);
    cwist_sstring_destroy(rendered);

    write_text(first, include_second);
    write_text(second, include_first);
    rendered = cwist_template_render_file(first, context);
    assert(rendered == NULL);

#ifdef CWIST_TEST_WRAP
    fail_alloc = 3;
    rendered = cwist_template_render_ex("prefix{{ name }}", context, &error);
    fail_alloc = 0;
    assert(rendered == NULL);
    assert_error(&error, CWIST_TEMPLATE_ERROR_NO_MEMORY, 0, "", NULL);
#endif

    cJSON_Delete(context);
    assert(unlink(partial) == 0);
    assert(unlink(first) == 0);
    assert(unlink(second) == 0);
    assert(rmdir(directory) == 0);
    test_template_inheritance();
    test_unclosed_child_block_is_an_error();
    test_unclosed_comment_is_an_error();
    test_override_origin_and_rooted_relpaths();
    test_elif_and_expressions();
    test_loop_metadata();
    test_block_super();
    test_nested_block_super_and_extends_hardening();
    test_raw_block();
    test_quoted_tag_delimiters();
    test_block_nesting_validation();
    test_include_does_not_leak_blocks();
    puts("test_template: all passed");
    return 0;
}
