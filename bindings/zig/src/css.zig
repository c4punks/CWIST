//! CSS composer: colors, a generated design system, minifying, bundling
//! and component-scoped class names.
//!
//! Generated text is returned as an `SString` owned by the caller. The
//! functions here keep no shared state and may be called from any thread;
//! a `Scope` is not thread safe.

const std = @import("std");
const support = @import("support.zig");
const root = @import("cwist.zig");
const http = @import("http.zig");

const c = support.c;
const Error = root.Error;
const z = support.z;
const SString = http.SString;

pub const Rgb = struct {
    r: u8 = 0,
    g: u8 = 0,
    b: u8 = 0,

    fn toC(self: Rgb) c.cwist_color_rgb {
        return .{ .r = self.r, .g = self.g, .b = self.b };
    }

    fn fromC(raw: c.cwist_color_rgb) Rgb {
        return .{ .r = raw.r, .g = raw.g, .b = raw.b };
    }

    /// Parses "#RRGGBB", "RRGGBB", "#RGB" or "RGB". Black for anything
    /// else, as the C function answers.
    pub fn fromHex(text: [:0]const u8) Rgb {
        if (support.hasNul(text)) return .{};
        return fromC(c.cwist_color_hex_to_rgb(text.ptr));
    }

    /// "#rrggbb" in lower case hex digits.
    pub fn toHex(self: Rgb) [7]u8 {
        var buf: [8]u8 = undefined;
        c.cwist_color_rgb_to_hex(self.toC(), &buf);
        return buf[0..7].*;
    }

    pub fn toHsl(self: Rgb) Hsl {
        const raw = c.cwist_color_rgb_to_hsl(self.toC());
        return .{ .h = raw.h, .s = raw.s, .l = raw.l };
    }
};

pub const Hsl = struct {
    /// Hue in degrees, 0 to 360.
    h: f32 = 0,
    /// Saturation, 0 to 1.
    s: f32 = 0,
    /// Lightness, 0 to 1.
    l: f32 = 0,

    pub fn toRgb(self: Hsl) Rgb {
        return Rgb.fromC(c.cwist_color_hsl_to_rgb(.{ .h = self.h, .s = self.s, .l = self.l }));
    }
};

/// The base values a design system is derived from.
pub const Config = struct {
    primary: Rgb,
    secondary: Rgb,
    roundness_px: f32,
    spacing_base_px: f32,
    dark_mode: bool,

    /// The defaults of `cwist_css_config_init`.
    pub fn init() Config {
        var raw: c.cwist_css_config = undefined;
        c.cwist_css_config_init(&raw);
        return .{
            .primary = Rgb.fromC(raw.primary_color),
            .secondary = Rgb.fromC(raw.secondary_color),
            .roundness_px = raw.roundness_px,
            .spacing_base_px = raw.spacing_base_px,
            .dark_mode = raw.is_dark_mode,
        };
    }

    fn toC(self: Config) c.cwist_css_config {
        return .{
            .primary_color = self.primary.toC(),
            .secondary_color = self.secondary.toC(),
            .roundness_px = self.roundness_px,
            .spacing_base_px = self.spacing_base_px,
            .is_dark_mode = self.dark_mode,
        };
    }

    /// The `:root` custom properties.
    pub fn variables(self: Config) Error!SString {
        const raw = self.toC();
        return SString.take(c.cwist_css_generate_variables(&raw)) orelse error.NoMemory;
    }

    /// The utility classes.
    pub fn utilityClasses(self: Config) Error!SString {
        const raw = self.toC();
        return SString.take(c.cwist_css_generate_utility_classes(&raw)) orelse error.NoMemory;
    }

    /// Variables and utility classes together.
    pub fn stylesheet(self: Config) Error!SString {
        const raw = self.toC();
        return SString.take(c.cwist_css_generate_stylesheet(&raw)) orelse error.NoMemory;
    }
};

/// Minifies a stylesheet without changing its meaning. Comments that
/// start with '!' are kept.
pub fn minify(text: [:0]const u8) Error!SString {
    return SString.take(c.cwist_css_minify(try z(text))) orelse error.NoMemory;
}

/// Joins up to 64 stylesheets in order, each followed by a newline, and
/// minifies the result when `minified` is set (the newlines then go).
/// `@import` is not resolved.
pub fn bundle(parts: []const [:0]const u8, minified: bool) Error!SString {
    var list: [64][*c]const u8 = undefined;
    if (parts.len > list.len) return error.BufferTooSmall;
    for (parts, 0..) |part, i| list[i] = try z(part);
    return SString.take(c.cwist_css_bundle(&list, parts.len, minified)) orelse error.NoMemory;
}

/// Class names scoped to one component: "btn" in scope "card" is always
/// "btn-" plus the same 8 hex digits, in every process.
///
/// `deinit` frees the scope; the names from `class` are then invalid.
pub const Scope = struct {
    raw: c.cwist_css_scope,

    pub fn init(component_name: [:0]const u8) Error!Scope {
        var self: Scope = .{ .raw = std.mem.zeroes(c.cwist_css_scope) };
        c.cwist_css_scope_init(&self.raw, try z(component_name));
        return self;
    }

    /// Safe to call twice.
    pub fn deinit(self: *Scope) void {
        c.cwist_css_scope_destroy(&self.raw);
    }

    /// The 8 hex digits every class of this scope ends with.
    pub fn suffix(self: *const Scope) []const u8 {
        return self.raw.suffix[0..8];
    }

    /// The scoped name of `base_class`, and marks the class as used. The
    /// string belongs to the scope. `error.Config` for a name that is not
    /// a plain ASCII identifier.
    pub fn class(self: *Scope, base_class: [:0]const u8) Error![:0]const u8 {
        return support.cString(c.cwist_css_scope_class(&self.raw, try z(base_class))) orelse error.Config;
    }

    /// Sets the declarations of `base_class`, replacing earlier ones.
    /// They are emitted as written: application CSS only, never untrusted
    /// input. `error.Config` for declarations with '<', '{', '}', an open
    /// comment or string.
    pub fn addRule(self: *Scope, base_class: [:0]const u8, declarations: [:0]const u8) Error!void {
        if (c.cwist_css_scope_add_rule(&self.raw, try z(base_class), try z(declarations)) != 0) return error.Config;
    }

    /// One rule per class that was requested with `class` and has
    /// declarations.
    pub fn stylesheet(self: *const Scope) Error!SString {
        return SString.take(c.cwist_css_scope_generate_stylesheet(&self.raw)) orelse error.NoMemory;
    }
};
