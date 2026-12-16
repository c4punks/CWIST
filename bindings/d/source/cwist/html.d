/**
 * Server-side HTML: the element builder, components, the CSS composer and
 * the template engine.
 *
 * None of these types is thread safe; build and render a tree on one thread.
 */
module cwist.html;

import cwist.base;
import cwist.c;
import cwist.http : Request, Response;

import core.stdc.stdlib : calloc, free;
import std.json : JSONValue;

/**
 * An HTML element and the tree below it. Owns the C element: the destructor
 * destroys the tree unless it was handed over (`add`, `release`, a response
 * or a component took it). Non-copyable; pass it on with `move` or as an
 * rvalue.
 */
struct Element
{
    private cwist_html_element_t* raw;

    @disable this(this);

    /// A new element. Throws when the tag is refused or allocation fails.
    static Element create(scope const(char)[] tag) @trusted
    {
        Element e;
        e.raw = cwist_html_element_create(cz(tag));
        if (e.raw is null)
            throw new CwistException("cwist_html_element_create failed");
        return e;
    }

    /// A new element with text content.
    static Element create(scope const(char)[] tag, scope const(char)[] text) @safe
    {
        auto e = create(tag);
        e.text(text);
        return e;
    }

    /// Takes ownership of a raw element (for example one a C component built).
    static Element adopt(cwist_html_element_t* el) @system
    {
        Element e;
        e.raw = el;
        return e;
    }

    ~this() @trusted
    {
        close();
    }

    /// Destroys the tree now. Calling it again does nothing.
    void close() @trusted
    {
        if (raw !is null)
        {
            cwist_html_element_destroy(raw);
            raw = null;
        }
    }

    /// The raw element, still owned by this value.
    cwist_html_element_t* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    /// True after `close`, `release` or a hand-over.
    bool isNull() const @safe pure nothrow @nogc
    {
        return raw is null;
    }

    /// Gives up ownership: the caller must destroy the element or attach it.
    cwist_html_element_t* release() @safe pure nothrow @nogc
    {
        auto p = raw;
        raw = null;
        return p;
    }

    private cwist_html_element_t* live() @safe
    {
        if (raw is null)
            throw new CwistException("HTML element is closed or was handed over");
        return raw;
    }

    /// Sets an attribute; the value is escaped when rendered.
    ref Element attr(scope const(char)[] key, scope const(char)[] value) return @trusted
    {
        auto k = cz(key);
        auto v = cz(value);
        cwist_html_element_add_attr(live(), k, v);
        return this;
    }

    /// Sets the id attribute.
    ref Element id(scope const(char)[] value) return @trusted
    {
        auto v = cz(value);
        cwist_html_element_set_id(live(), v);
        return this;
    }

    /// Adds a CSS class.
    ref Element addClass(scope const(char)[] name) return @trusted
    {
        auto v = cz(name);
        cwist_html_element_add_class(live(), v);
        return this;
    }

    /// Sets the text content (escaped when rendered, except in script and style).
    ref Element text(scope const(char)[] value) return @trusted
    {
        auto v = cz(value);
        cwist_html_element_set_text(live(), v);
        return this;
    }

    /// Appends `child`, which is consumed: this tree owns it from now on.
    ref Element add(Element child) return @trusted
    {
        auto parent = live();
        if (child.raw is null)
            throw new CwistException("child element is closed or was handed over");
        cwist_html_element_add_child(parent, child.release());
        return this;
    }

    /// Renders the tree to HTML. The tree is unchanged.
    string render() @trusted
    {
        auto s = cwist_html_render(live());
        if (s is null)
            throw new CwistException("cwist_html_render failed");
        return takeSString(s);
    }
}

/**
 * Builds one root element from properties and child elements. Children left
 * in the array when the delegate returns (or throws) are destroyed; take the
 * ones to keep with `move` or attach them with `add(move(child))`.
 */
alias ComponentRender = Element delegate(const(void)* props, Element[] children);

private struct RenderFrame
{
    ComponentRender render;
    const(void)* props;
}

private extern (C) cwist_html_element_t* componentTrampoline(const(void)* props, cwist_html_element_t** children,
        size_t count) nothrow
{
    auto frame = cast(RenderFrame*) props;
    Element[] kids;
    cwist_html_element_t* root;
    try
    {
        kids = new Element[count];
        foreach (i; 0 .. count)
            kids[i].raw = children[i];
    }
    catch (Throwable)
    {
        // Nothing was handed to D: the children are still ours to release.
        foreach (i; 0 .. count)
        {
            try
                cwist_html_element_destroy(children[i]);
            catch (Throwable)
            {
            }
        }
        return null;
    }
    try
    {
        if (frame !is null && frame.render !is null)
        {
            auto made = frame.render(frame.props, kids);
            root = made.release();
        }
    }
    catch (Throwable)
        root = null;
    foreach (ref k; kids)
    {
        try
            k.close();
        catch (Throwable)
        {
        }
    }
    return root;
}

/**
 * A named, reusable render unit. The render delegate is kept by this value
 * and travels to C as the instance's props pointer, so one component may be
 * instantiated from several threads as long as the delegate allows it.
 * Non-copyable; elements it produced outlive it.
 */
struct Component
{
    private cwist_html_component_t* raw;
    private ComponentRender render;

    @disable this(this);

    /// A component named `name` (copied) that renders with `render`.
    static Component create(scope const(char)[] name, ComponentRender render) @trusted
    {
        if (render is null)
            throw new CwistException("a component needs a render delegate");
        Component c;
        c.raw = cwist_html_component_create(cz(name), &componentTrampoline);
        if (c.raw is null)
            throw new CwistException("cwist_html_component_create failed");
        c.render = render;
        return c;
    }

    ~this() @trusted
    {
        close();
    }

    /// Destroys the component. Calling it again does nothing.
    void close() @trusted
    {
        if (raw !is null)
        {
            cwist_html_component_destroy(raw);
            raw = null;
        }
    }

    /// The raw component, still owned by this value.
    cwist_html_component_t* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    /// The name given at creation.
    string name() @trusted
    {
        return cstr(cwist_html_component_name(live())).idup;
    }

    private cwist_html_component_t* live() @safe
    {
        if (raw is null)
            throw new CwistException("component is closed");
        return raw;
    }

    /**
     * Renders one instance. Every element in `children` is consumed, also
     * when rendering fails. Throws when the render delegate throws or
     * returns no element.
     */
    Element instantiate(const(void)* props = null, Element[] children = null) @trusted
    {
        auto comp = live();
        auto frame = RenderFrame(render, props);
        auto raws = new cwist_html_element_t*[children.length];
        foreach (i, ref c; children)
            raws[i] = c.release();
        auto root = cwist_html_component_instantiate(comp, &frame, raws.ptr, raws.length);
        if (root is null)
            throw new CwistException("component did not render");
        return Element.adopt(root);
    }
}

// The bodies of the `Response` methods that take an `Element`.

package void htmlBody(Response res, ref Element root, bool document) @trusted
{
    if (root.isNull)
        throw new CwistException("HTML element is closed or was handed over");
    res.setHtml(root.release(), document);
}

package void htmlView(Response res, Request req, ref Element content) @trusted
{
    if (content.isNull)
        throw new CwistException("HTML element is closed or was handed over");
    res.setView(req, content.release());
}

package void htmlView(Response res, Request req, ref Element content, ref Component layout, const(void)* layoutProps) @trusted
{
    if (content.isNull)
        throw new CwistException("HTML element is closed or was handed over");
    auto comp = layout.live();
    auto frame = RenderFrame(layout.render, layoutProps);
    res.setView(req, content.release(), comp, &frame);
}

package void htmlOob(Response res, Request req, ref Element el) @trusted
{
    if (el.isNull)
        throw new CwistException("HTML element is closed or was handed over");
    res.addOob(req, el.release());
}

// --- CSS ---

/// An RGB colour (`r`, `g`, `b`: 0 to 255).
alias Rgb = cwist_color_rgb;
/// An HSL colour (`h` in degrees, `s` and `l` from 0 to 1).
alias Hsl = cwist_color_hsl;
/// The inputs of the generated design system (colours, roundness, spacing, dark mode).
alias CssConfig = cwist_css_config;

/// RGB to HSL.
Hsl rgbToHsl(Rgb rgb) @trusted
{
    return cwist_color_rgb_to_hsl(rgb);
}

/// HSL to RGB.
Rgb hslToRgb(Hsl hsl) @trusted
{
    return cwist_color_hsl_to_rgb(hsl);
}

/// Parses "#RRGGBB", "RRGGBB", "#RGB" or "RGB"; black when the text is not a colour.
Rgb hexToRgb(scope const(char)[] hex) @trusted
{
    return cwist_color_hex_to_rgb(cz(hex));
}

/// Formats a colour as "#rrggbb".
string rgbToHex(Rgb rgb) @trusted
{
    char[8] buf = 0;
    cwist_color_rgb_to_hex(rgb, buf.ptr);
    return cstr(buf.ptr).idup;
}

/// A configuration with the library defaults.
CssConfig cssConfig() @trusted
{
    auto cfg = zeroed!CssConfig();
    cwist_css_config_init(&cfg);
    return cfg;
}

private string css(cwist_sstring* s, string what) @system
{
    if (s is null)
        throw new CwistException(what ~ " failed");
    return takeSString(s);
}

/// The `:root` custom properties derived from `cfg`.
string cssVariables(CssConfig cfg) @trusted
{
    return css(cwist_css_generate_variables(&cfg), "cwist_css_generate_variables");
}

/// The utility classes derived from `cfg`.
string cssUtilityClasses(CssConfig cfg) @trusted
{
    return css(cwist_css_generate_utility_classes(&cfg), "cwist_css_generate_utility_classes");
}

/// Variables and utility classes in one stylesheet.
string cssStylesheet(CssConfig cfg) @trusted
{
    return css(cwist_css_generate_stylesheet(&cfg), "cwist_css_generate_stylesheet");
}

/// Minifies a stylesheet without changing its meaning.
string cssMinify(scope const(char)[] source) @trusted
{
    return css(cwist_css_minify(cz(source)), "cwist_css_minify");
}

/// Joins stylesheets in order, optionally minified.
string cssBundle(scope const(string)[] parts, bool minify = false) @trusted
{
    return css(cwist_css_bundle(cast(const(char*)*) czArray(parts), parts.length, minify), "cwist_css_bundle");
}

/**
 * Class names scoped to one component: "btn" in scope "card" is always the
 * same "btn-<8 hex digits>". Owns the C scope. Non-copyable, not thread safe.
 */
struct CssScope
{
    private cwist_css_scope* raw;

    @disable this(this);

    /// A scope whose suffix is derived from `componentName`.
    static CssScope create(scope const(char)[] componentName) @trusted
    {
        auto name = cz(componentName);
        CssScope s;
        s.raw = cast(cwist_css_scope*) calloc(1, cwist_css_scope.sizeof);
        if (s.raw is null)
            throw new CwistException("out of memory");
        cwist_css_scope_init(s.raw, name);
        return s;
    }

    ~this() @trusted
    {
        close();
    }

    /// Releases the scope. Calling it again does nothing.
    void close() @trusted
    {
        if (raw !is null)
        {
            cwist_css_scope_destroy(raw);
            free(raw);
            raw = null;
        }
    }

    private cwist_css_scope* live() @safe
    {
        if (raw is null)
            throw new CwistException("CSS scope is closed");
        return raw;
    }

    /// The 8 hex digit suffix every class of this scope carries.
    string suffix() @trusted
    {
        return cstr(live().suffix.ptr).idup;
    }

    /// The scoped name of `baseClass`, marking it as used. Throws for an invalid identifier.
    string className(scope const(char)[] baseClass) @trusted
    {
        auto p = cwist_css_scope_class(live(), cz(baseClass));
        if (p is null)
            throw new CwistException("invalid CSS class name");
        return cstr(p).idup;
    }

    /**
     * Attaches declarations ("padding: 4px; color: red;") to a base class,
     * replacing earlier ones. The text is emitted verbatim: application CSS
     * only, never user input. Throws when the class or the text is refused.
     */
    ref CssScope rule(scope const(char)[] baseClass, scope const(char)[] declarations) return @trusted
    {
        auto c = cz(baseClass);
        auto d = cz(declarations);
        if (cwist_css_scope_add_rule(live(), c, d) != 0)
            throw new CwistException("CSS rule refused");
        return this;
    }

    /// One rule per class that is used and has declarations.
    string stylesheet() @trusted
    {
        return css(cwist_css_scope_generate_stylesheet(live()), "cwist_css_scope_generate_stylesheet");
    }
}

// --- Templates ---

/// Why a template did not render.
enum TemplateErrorCode : cwist_template_error_code_t
{
    invalidArgument = CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT,
    unclosedTag = CWIST_TEMPLATE_ERROR_UNCLOSED_TAG,
    unclosedBlock = CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK,
    depth = CWIST_TEMPLATE_ERROR_DEPTH,
    io = CWIST_TEMPLATE_ERROR_IO,
    noMemory = CWIST_TEMPLATE_ERROR_NO_MEMORY,
    forbidden = CWIST_TEMPLATE_ERROR_FORBIDDEN,
}

/// A template that could not be rendered, with the engine's diagnostic.
class TemplateException : CwistException
{
    /// The reason.
    TemplateErrorCode code;
    /// Zero-based byte offset in `filePath` (or in the source string when it is empty).
    size_t byteOffset;
    /// "variable", "control", "if", "for", "include", or null.
    string tagType;
    /// The file the offset refers to; empty for the source string.
    string filePath;

    this(string msg, TemplateErrorCode code, size_t byteOffset, string tagType, string filePath,
            string file = __FILE__, size_t line = __LINE__) @safe pure nothrow
    {
        super(msg, file, line);
        this.code = code;
        this.byteOffset = byteOffset;
        this.tagType = tagType;
        this.filePath = filePath;
    }
}

private string rendered(cwist_sstring* s, cwist_template_error_t* err) @system
{
    import std.conv : to;

    if (s !is null)
        return takeSString(s);
    const code = cast(TemplateErrorCode) err.code;
    auto path = cstr(err.file_path.ptr).idup;
    auto tag = err.tag_type is null ? null : cstr(err.tag_type).idup;
    throw new TemplateException("template error: " ~ code.to!string ~ " at byte " ~ err.byte_offset.to!string
            ~ (path.length ? " of " ~ path : ""), code, err.byte_offset, tag, path);
}

/**
 * Renders a template string against `context`. Values are HTML-escaped
 * unless the template says `| safe`. With `includeRoot`, every
 * `{% include %}` must resolve inside that directory. Throws
 * `TemplateException` on failure.
 */
string renderTemplate(scope const(char)[] source, JSONValue context = JSONValue.init,
        scope const(char)[] includeRoot = null) @trusted
{
    auto src = cz(source);
    auto root = czOpt(includeRoot);
    auto ctx = context.isNull ? null : toCJson(context);
    scope (exit)
        cJSON_Delete(ctx);
    auto err = new cwist_template_error_t;
    auto s = root is null ? cwist_template_render_ex(src, ctx, err) : cwist_template_render_rooted(src, ctx, root, err);
    return rendered(s, err);
}

/// `renderTemplate` for a template file; relative includes resolve against the including file.
string renderTemplateFile(scope const(char)[] path, JSONValue context = JSONValue.init,
        scope const(char)[] includeRoot = null) @trusted
{
    auto file = cz(path);
    auto root = czOpt(includeRoot);
    auto ctx = context.isNull ? null : toCJson(context);
    scope (exit)
        cJSON_Delete(ctx);
    auto err = new cwist_template_error_t;
    auto s = root is null ? cwist_template_render_file_ex(file, ctx, err)
        : cwist_template_render_file_rooted(file, ctx, root, err);
    return rendered(s, err);
}

unittest
{
    import core.lifetime : move;
    import std.algorithm.searching : canFind, startsWith;
    import std.file : mkdirRecurse, rmdirRecurse, tempDir, write;
    import std.json : parseJSON;
    import std.path : buildPath;

    // Elements: attributes, escaping, ownership hand-over.
    auto list = Element.create("ul");
    list.id("menu").addClass("nav").attr("data-x", `a"b`);
    list.add(Element.create("li", "one <b>"));
    auto item = Element.create("li");
    item.text("two");
    list.add(move(item));
    assert(item.isNull);
    assert(throws({ item.text("x"); }));
    assert(throws({ list.add(move(item)); }));
    assert(throws({ list.attr("a\0b", "v"); }));
    const html = list.render();
    assert(html.canFind(`id="menu"`) && html.canFind("nav") && html.canFind("one &lt;b&gt;") && html.canFind("<li>two</li>"),
            html);
    assert(html.canFind("&quot;") && !html.canFind(`a"b`), html);
    auto raw = list.release();
    assert(list.isNull && throws({ list.render(); }));
    auto back = Element.adopt(raw);
    assert(back.render() == html);
    back.close();
    back.close();

    // Components: props and children reach the delegate; unused children are released.
    int calls;
    auto card = Component.create("card", (const(void)* props, Element[] children) {
        calls++;
        auto box = Element.create("section");
        box.addClass("card");
        if (props !is null)
            box.attr("title", *cast(string*) props);
        if (children.length)
            box.add(move(children[0])); // a second child is dropped
        return box;
    });
    assert(card.name == "card");
    string title = "Hello";
    auto kids = new Element[2];
    kids[0] = Element.create("p", "kept");
    kids[1] = Element.create("p", "dropped");
    auto out1 = card.instantiate(&title, kids);
    assert(kids[0].isNull && kids[1].isNull);
    auto text1 = out1.render();
    assert(text1.canFind(`title="Hello"`) && text1.canFind("kept") && !text1.canFind("dropped"), text1);
    assert(card.instantiate().render().canFind("card"));
    assert(calls == 2);
    auto failing = Component.create("bad", (const(void)* props, Element[] children) {
        if (children.length)
            throw new Exception("render failed");
        return Element.init;
    });
    auto lost = new Element[1];
    lost[0] = Element.create("p");
    assert(throws({ failing.instantiate(null, lost); }));
    assert(lost[0].isNull);
    assert(throws({ failing.instantiate(); })); // no root element
    assert(throws({ auto c = Component.create("", (const(void)* p, Element[] c) => Element.create("p")); }));
    assert(throws({ auto c = Component.create("x", null); }));
    failing.close();
    failing.close();
    assert(throws({ failing.instantiate(); }));

    // Colours and the generated design system.
    auto red = hexToRgb("#FF0000");
    assert(red.r == 255 && red.g == 0 && red.b == 0);
    assert(rgbToHex(hslToRgb(rgbToHsl(red))) == "#ff0000");
    assert(rgbToHex(hexToRgb("0f0")) == "#00ff00");
    auto cfg = cssConfig();
    cfg.primary_color = red;
    cfg.is_dark_mode = true;
    auto vars = cssVariables(cfg);
    assert(vars.canFind(":root") && vars.canFind("--"), vars);
    assert(cssUtilityClasses(cfg).length > 0);
    assert(cssStylesheet(cfg).length >= vars.length);
    assert(cssMinify("a { color: red ; }\n/* note */ b { margin: 0 }") == "a{color:red}b{margin:0}");
    assert(cssBundle(["a { x: 1 }", "b { y: 2 }"], true) == "a{x:1}b{y:2}");
    assert(cssBundle(null) == "");
    assert(throws({ cssMinify("a\0b"); }));

    // Scoped classes.
    auto scope_ = CssScope.create("card");
    assert(scope_.suffix.length == 8);
    const btn = scope_.className("btn");
    assert(btn == "btn-" ~ scope_.suffix && scope_.className("btn") == btn);
    scope_.rule("btn", "padding: 4px;").rule("unused", "color: red;");
    const sheet = scope_.stylesheet();
    assert(sheet.canFind("." ~ btn) && sheet.canFind("padding: 4px;") && !sheet.canFind("unused"), sheet);
    assert(throws({ scope_.className("1bad"); }));
    assert(throws({ scope_.rule("btn", "color: red; } body { x: y"); }));
    scope_.close();
    scope_.close();
    assert(throws({ scope_.className("btn"); }));

    // Templates.
    auto ctx = parseJSON(`{"name":"<Ada>","items":[{"n":"a"},{"n":"b"}],"on":true}`);
    assert(renderTemplate("Hi {{ name }}!{% if on %} yes{% endif %}{% for i in items %} {{ i.n | upper }}{% endfor %}", ctx)
            == "Hi &lt;Ada&gt;! yes A B");
    assert(renderTemplate("{{ name | safe }}", ctx) == "<Ada>");
    assert(renderTemplate("plain") == "plain");
    try
    {
        renderTemplate("ab {{ name", ctx);
        assert(false);
    }
    catch (TemplateException e)
    {
        assert(e.code == TemplateErrorCode.unclosedTag && e.byteOffset == 3 && e.tagType == "variable", e.msg);
        assert(e.filePath.length == 0);
    }
    const dir = buildPath(tempDir, "cwist-d-unittest-html");
    mkdirRecurse(buildPath(dir, "views"));
    scope (exit)
        rmdirRecurse(dir);
    write(buildPath(dir, "views", "part.html"), "[{{ name }}]");
    write(buildPath(dir, "views", "page.html"), `<p>{% include "part.html" %}</p>`);
    write(buildPath(dir, "secret.html"), "secret");
    write(buildPath(dir, "views", "escape.html"), `{% include "../secret.html" %}`);
    assert(renderTemplateFile(buildPath(dir, "views", "page.html"), ctx) == "<p>[&lt;Ada&gt;]</p>");
    assert(renderTemplateFile(buildPath(dir, "views", "page.html"), ctx, buildPath(dir, "views")) == "<p>[&lt;Ada&gt;]</p>");
    assert(renderTemplate(`{% include "part.html" %}`, ctx, buildPath(dir, "views")) == "[&lt;Ada&gt;]");
    assert(renderTemplateFile(buildPath(dir, "views", "escape.html"), ctx) == "secret");
    try
    {
        renderTemplateFile(buildPath(dir, "views", "escape.html"), ctx, buildPath(dir, "views"));
        assert(false);
    }
    catch (TemplateException e)
        assert(e.code == TemplateErrorCode.forbidden && e.tagType == "include", e.msg);
    try
    {
        renderTemplateFile(buildPath(dir, "missing.html"));
        assert(false);
    }
    catch (TemplateException e)
        assert(e.code == TemplateErrorCode.io, e.msg);
    assert(throws({ renderTemplate("x", JSONValue.init, buildPath(dir, "nowhere")); }));
}
