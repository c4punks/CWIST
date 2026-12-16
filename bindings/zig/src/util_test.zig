//! Helpers for the in-memory tests.

const std = @import("std");

pub fn testRequest(comptime method_line: []const u8, comptime extra: []const u8, comptime body_text: []const u8) []const u8 {
    return std.fmt.comptimePrint(
        "{s} HTTP/1.1\r\nHost: localhost\r\n{s}Content-Length: {d}\r\n\r\n{s}",
        .{ method_line, extra, body_text.len, body_text },
    );
}

pub fn bodyOf(response: []const u8) []const u8 {
    const split = std.mem.indexOf(u8, response, "\r\n\r\n") orelse return "";
    return response[split + 4 ..];
}

pub fn has(haystack: []const u8, needle: []const u8) bool {
    return std.mem.indexOf(u8, haystack, needle) != null;
}

/// Case-insensitive `has`, for header names.
pub fn hasHeader(haystack: []const u8, needle: []const u8) bool {
    if (needle.len > haystack.len) return false;
    var i: usize = 0;
    while (i + needle.len <= haystack.len) : (i += 1) {
        if (std.ascii.eqlIgnoreCase(haystack[i .. i + needle.len], needle)) return true;
    }
    return false;
}

/// Forces semantic analysis of every declaration of the given types, so a
/// wrapper that no test calls still has to compile.
pub fn refAll(comptime types: anytype) void {
    inline for (types) |T| std.testing.refAllDecls(T);
}
