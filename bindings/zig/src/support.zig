//! Helpers shared by the wrapper files: error checks, C string conversion,
//! callback context casts and the owned string types CWIST hands back.

const std = @import("std");

pub const c = @import("c");

/// Checks a `cwist_error_t` and releases it, as C callers must.
pub fn consume(err_in: c.cwist_error_t) bool {
    var err = err_in;
    const ok = c.cwist_error_is_ok_extern(&err);
    c.cwist_error_dispose(&err);
    return ok;
}

/// Bytes of a `cwist_sstring`, or "" when it is NULL or empty.
pub fn sstringBytes(s: [*c]const c.cwist_sstring) []const u8 {
    if (s == null) return "";
    const str = s.*;
    if (str.data == null or str.size == 0) return "";
    return str.data[0..str.size];
}

/// A NUL-terminated C string returned by CWIST, or null.
pub fn cString(p: [*c]const u8) ?[:0]const u8 {
    if (p == null) return null;
    return std.mem.span(@as([*:0]const u8, @ptrCast(p)));
}

/// `len` bytes at `p`, or null when `p` is NULL.
pub fn cBytes(p: [*c]const u8, len: usize) ?[]const u8 {
    if (p == null) return null;
    return p[0..len];
}

/// True when `s` holds a NUL byte, which a C string cannot carry.
pub fn hasNul(s: []const u8) bool {
    return std.mem.indexOfScalar(u8, s, 0) != null;
}

/// The C pointer of `s`; `error.InteriorNul` when `s` holds a NUL byte
/// before its terminator (C would silently see a shorter string).
pub fn z(s: [:0]const u8) error{InteriorNul}![*c]const u8 {
    if (hasNul(s)) return error.InteriorNul;
    return s.ptr;
}

/// `z` for an optional string; null maps to NULL.
pub fn zOpt(s: ?[:0]const u8) error{InteriorNul}![*c]const u8 {
    return if (s) |v| z(v) else null;
}

pub fn checkContext(comptime Context: type) void {
    switch (@typeInfo(Context)) {
        .void, .pointer => {},
        else => @compileError("a context must be a pointer or void, not " ++ @typeName(Context)),
    }
}

/// The C user context for a Zig context.
pub fn ctxPtr(context: anytype) ?*anyopaque {
    const Context = @TypeOf(context);
    if (Context == void) return null;
    return @ptrCast(@constCast(context));
}

/// Turns the C user context back into the Zig context.
pub fn ctxCast(comptime Context: type, p: ?*anyopaque) Context {
    if (Context == void) return {};
    return @ptrCast(@alignCast(p.?));
}

/// Turns a callback's `void`, `!void`, `T` or `!T` result into `?T`: an
/// error becomes null, so no Zig error crosses into C.
pub fn okOrNull(comptime T: type, result: anytype) ?T {
    return switch (@typeInfo(@TypeOf(result))) {
        .error_union => result catch null,
        else => result,
    };
}

/// True when a callback returning `void` or `!void` succeeded.
pub fn succeeded(result: anytype) bool {
    switch (@typeInfo(@TypeOf(result))) {
        .void => return true,
        .error_union => {
            result catch return false;
            return true;
        },
        else => @compileError("a callback must return void or !void"),
    }
}

/// A NUL-terminated string allocated by CWIST and owned by the caller.
/// `deinit` releases it with `cwist_free`; do not free it any other way.
pub const CwistString = struct {
    ptr: [*:0]u8,
    len: usize,

    /// Takes ownership of a `cwist_alloc`ed C string; null for NULL.
    pub fn take(p: [*c]u8) ?CwistString {
        if (p == null) return null;
        const s: [*:0]u8 = @ptrCast(p);
        return .{ .ptr = s, .len = std.mem.len(s) };
    }

    /// Takes ownership of `len` bytes at `p` (binary safe); null for NULL.
    pub fn takeLen(p: [*c]u8, len: usize) ?CwistString {
        if (p == null) return null;
        return .{ .ptr = @ptrCast(p), .len = len };
    }

    /// The bytes, valid until `deinit`.
    pub fn bytes(self: CwistString) [:0]const u8 {
        return self.ptr[0..self.len :0];
    }

    pub fn deinit(self: CwistString) void {
        c.cwist_free(self.ptr);
    }
};

/// Binary data allocated by CWIST and owned by the caller. `deinit`
/// releases it with `cwist_free`.
pub const CwistBytes = struct {
    ptr: [*]u8,
    len: usize,

    /// Takes ownership of `len` bytes at `p`; null for NULL.
    pub fn take(p: [*c]u8, len: usize) ?CwistBytes {
        if (p == null) return null;
        return .{ .ptr = @ptrCast(p), .len = len };
    }

    /// The bytes, valid until `deinit`.
    pub fn bytes(self: CwistBytes) []const u8 {
        return self.ptr[0..self.len];
    }

    pub fn deinit(self: CwistBytes) void {
        c.cwist_free(self.ptr);
    }
};

/// Copies a `cwist_alloc`ed C string into `allocator` memory and frees the
/// original. Null for NULL.
pub fn dupeAndFree(allocator: std.mem.Allocator, p: [*c]u8) std.mem.Allocator.Error!?[]u8 {
    const owned = CwistString.take(p) orelse return null;
    defer owned.deinit();
    return try allocator.dupe(u8, owned.bytes());
}
