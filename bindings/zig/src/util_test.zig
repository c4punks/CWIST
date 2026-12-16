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

extern "c" fn fflush(stream: ?*anyopaque) c_int;
extern "c" fn close(fd: c_int) c_int;

/// Redirects a file descriptor (1 or 2) into a pipe, so a test can read
/// what C code printed. The test runner talks to the build over stdout, so
/// output written there by C must be captured.
pub const Capture = struct {
    saved: c_int,
    read_fd: c_int,
    target: c_int,

    pub fn begin(target: c_int) !Capture {
        _ = fflush(null);
        var fds: [2]std.c.fd_t = undefined;
        if (std.c.pipe(&fds) != 0) return error.Pipe;
        const saved = std.c.dup(target);
        if (saved < 0) return error.Dup;
        if (std.c.dup2(fds[1], target) < 0) return error.Dup;
        _ = close(fds[1]);
        return .{ .saved = saved, .read_fd = fds[0], .target = target };
    }

    /// Restores the descriptor and returns what was written (up to
    /// `buf.len` bytes; keep the output well under a pipe buffer).
    pub fn end(self: Capture, buf: []u8) []u8 {
        _ = fflush(null);
        _ = std.c.dup2(self.saved, self.target);
        _ = close(self.saved);
        const n = std.c.read(self.read_fd, buf.ptr, buf.len);
        _ = close(self.read_fd);
        return buf[0..@intCast(@max(n, 0))];
    }
};

/// `std.fmt.bufPrint` with a NUL terminator.
pub fn printZ(buf: []u8, comptime fmt: []const u8, args: anytype) ![:0]u8 {
    return std.mem.printSentinel(buf, fmt, args, 0);
}
