//! HTML element builder and components.

const std = @import("std");
const support = @import("support.zig");
const root = @import("cwist.zig");
const http = @import("http.zig");

const c = support.c;
const Error = root.Error;
const z = support.z;

/// One HTML element and the tree below it.
///
/// Ownership: an element from `init` (or `Component.instantiate`) is owned
/// by the caller until it is handed over: `child` gives it to a parent,
/// `Response.setHtml`, `setView` and `addOob` consume it. Otherwise call
/// `deinit`, which also destroys its children. After a hand-over the value
/// must not be used. Not thread safe.
pub const Element = struct {
    raw: *c.cwist_html_element_t,

    pub fn init(tag: [:0]const u8) Error!Element {
        const raw = c.cwist_html_element_create(try z(tag));
        if (raw == null) return error.NoMemory;
        return .{ .raw = raw };
    }

    /// An element with text content, for short leaf nodes.
    pub fn initText(tag: [:0]const u8, content: [:0]const u8) Error!Element {
        const el = try init(tag);
        errdefer el.deinit();
        try el.text(content);
        return el;
    }

    pub fn deinit(self: Element) void {
        c.cwist_html_element_destroy(self.raw);
    }

    /// Sets an attribute; the value is escaped when rendered.
    pub fn attr(self: Element, key: [:0]const u8, value: [:0]const u8) Error!void {
        c.cwist_html_element_add_attr(self.raw, try z(key), try z(value));
    }

    pub fn id(self: Element, value: [:0]const u8) Error!void {
        c.cwist_html_element_set_id(self.raw, try z(value));
    }

    /// Adds a CSS class to the `class` attribute.
    pub fn class(self: Element, name: [:0]const u8) Error!void {
        c.cwist_html_element_add_class(self.raw, try z(name));
    }

    /// Sets the inner text, escaped when rendered (except inside `script`
    /// and `style`).
    pub fn text(self: Element, content: [:0]const u8) Error!void {
        c.cwist_html_element_set_text(self.raw, try z(content));
    }

    /// Appends `kid`, which the parent owns from now on.
    pub fn child(self: Element, kid: Element) void {
        c.cwist_html_element_add_child(self.raw, kid.raw);
    }

    /// Renders the tree to HTML. The element is not consumed; the string is
    /// owned by the caller.
    pub fn render(self: Element) Error!http.SString {
        return http.SString.take(c.cwist_html_render(self.raw)) orelse error.NoMemory;
    }
};

/// The child elements handed to a component's render function. Each one
/// taken with `take` belongs to the render function (attach it or destroy
/// it); the ones left are destroyed when the render function returns.
pub const Children = struct {
    items: []?*c.cwist_html_element_t,

    pub fn len(self: Children) usize {
        return self.items.len;
    }

    /// Takes child `index`; null when it is absent or already taken.
    pub fn take(self: Children, index: usize) ?Element {
        if (index >= self.items.len) return null;
        const raw = self.items[index] orelse return null;
        self.items[index] = null;
        return .{ .raw = raw };
    }

    /// Appends every remaining child to `parent`.
    pub fn appendTo(self: Children, parent: Element) void {
        for (0..self.items.len) |i| {
            if (self.take(i)) |kid| parent.child(kid);
        }
    }

    fn destroyRest(self: Children) void {
        for (self.items) |*slot| {
            if (slot.*) |raw| c.cwist_html_element_destroy(raw);
            slot.* = null;
        }
    }
};

/// A reusable render unit: a name plus a render function.
///
/// `Props` is the type the render function reads its properties from; the
/// C API passes it through as an untyped pointer, so every `instantiate`
/// and `Response.setView` call for this component must pass a `*const
/// Props` (or null). The component is owned by the caller (`deinit`); the
/// elements it produced are independent of it. A component may be shared
/// between threads when its render function is thread safe.
pub fn Component(comptime Props: type) type {
    return struct {
        raw: *c.cwist_html_component_t,

        const Self = @This();

        /// `render` is `fn (?*const Props, Children) ?Element` or
        /// `!Element`. Returning null or an error fails the instantiation;
        /// children not taken are destroyed either way.
        pub fn init(name_text: [:0]const u8, comptime render: anytype) Error!Self {
            const Tramp = struct {
                fn call(
                    props: ?*const anyopaque,
                    kids: [*c][*c]c.cwist_html_element_t,
                    count: usize,
                ) callconv(.c) [*c]c.cwist_html_element_t {
                    const typed: ?*const Props = if (@sizeOf(Props) == 0)
                        null
                    else if (props) |p|
                        @ptrCast(@alignCast(p))
                    else
                        null;
                    const items: []?*c.cwist_html_element_t = if (kids == null or count == 0)
                        &.{}
                    else
                        @as([*]?*c.cwist_html_element_t, @ptrCast(kids))[0..count];
                    const children: Children = .{ .items = items };
                    defer children.destroyRest();
                    const el = support.okOrNull(Element, render(typed, children)) orelse return null;
                    return el.raw;
                }
            };
            const raw = c.cwist_html_component_create(try z(name_text), &Tramp.call);
            if (raw == null) return error.NoMemory;
            return .{ .raw = raw.? };
        }

        pub fn deinit(self: Self) void {
            c.cwist_html_component_destroy(self.raw);
        }

        /// The name given at `init`, valid until `deinit`.
        pub fn name(self: Self) []const u8 {
            return support.cString(c.cwist_html_component_name(self.raw)) orelse "";
        }

        /// Renders one instance. Every element in `children` is consumed,
        /// also on failure. Returns the new tree, owned by the caller.
        pub fn instantiate(self: Self, props: ?*const Props, children: []const Element) Error!Element {
            var buf: [16][*c]c.cwist_html_element_t = undefined;
            if (children.len > buf.len) {
                for (children) |kid| kid.deinit();
                return error.Rejected;
            }
            for (children, 0..) |kid, i| buf[i] = kid.raw;
            const raw = c.cwist_html_component_instantiate(
                self.raw,
                if (props) |p| @ptrCast(p) else null,
                if (children.len == 0) null else &buf,
                children.len,
            );
            if (raw == null) return error.Rejected;
            return .{ .raw = raw };
        }
    };
}
