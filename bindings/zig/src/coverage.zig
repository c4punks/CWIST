//! `zig build api-coverage`: build.zig copies this file next to the API
//! baseline and api-unbound.txt, then compiles it against the translated C
//! module. Compilation fails when a baseline function is missing from `c`
//! (or translate-c could not translate it) and is not listed as unbound, or
//! when a listed function is translated after all. Functions translate-c
//! cannot translate (`_Atomic` parameters) count when src/c_atomic.zig
//! declares them.

const std = @import("std");
const builtin = @import("builtin");
const c = @import("c");
const c_atomic = @import("c_atomic");

const baseline = @embedFile("baseline.txt");
const unbound = @embedFile("unbound.txt");
/// bindings/platform-only.txt: `name  os  # reason` for functions declared
/// on one OS only; they must exist on that OS and be absent elsewhere.
const platform_only = @embedFile("platform-only.txt");

const host_os = switch (builtin.os.tag) {
    .linux => "linux",
    .macos => "macos",
    else => "other",
};

/// The OS a platform-only function belongs to, or null.
fn onlyOn(comptime name: []const u8) ?[]const u8 {
    @setEvalBranchQuota(1_000_000);
    var lines = std.mem.tokenizeScalar(u8, platform_only, '\n');
    while (lines.next()) |line| {
        const body = line[0 .. std.mem.indexOfScalar(u8, line, '#') orelse line.len];
        var fields = std.mem.tokenizeAny(u8, body, " \t\r");
        const n = fields.next() orelse continue;
        const os = fields.next() orelse continue;
        if (std.mem.eql(u8, n, name)) return os;
    }
    return null;
}

fn isUnbound(comptime name: []const u8) bool {
    @setEvalBranchQuota(1_000_000);
    var lines = std.mem.tokenizeScalar(u8, unbound, '\n');
    while (lines.next()) |line| {
        if (line.len == 0 or line[0] == '#') continue;
        const colon = std.mem.indexOfScalar(u8, line, ':') orelse line.len;
        if (std.mem.eql(u8, std.mem.trim(u8, line[0..colon], " \t\r"), name)) return true;
    }
    return false;
}

fn checkSection(comptime header: []const u8) usize {
    @setEvalBranchQuota(100_000_000);
    const start = (std.mem.indexOf(u8, baseline, header) orelse @compileError("baseline has no " ++ header)) + header.len;
    const after = baseline[start..];
    const body = after[(std.mem.indexOfScalar(u8, after, '\n') orelse 0) + 1 ..];
    const end = std.mem.indexOf(u8, body, "\n== ") orelse body.len;
    var lines = std.mem.tokenizeScalar(u8, body[0..end], '\n');
    var count: usize = 0;
    while (lines.next()) |raw| {
        const name = std.mem.trim(u8, raw, " \t\r");
        if (name.len == 0 or name[0] == '#') continue;
        const listed = isUnbound(name);
        if (onlyOn(name)) |os| {
            if (!std.mem.eql(u8, os, host_os)) {
                if (@hasDecl(c, name))
                    @compileError(name ++ " is " ++ os ++ "-only in bindings/platform-only.txt but declared on " ++ host_os);
                continue;
            }
        }
        if (@hasDecl(c_atomic, name)) {
            // translate-c cannot translate it; src/c_atomic.zig declares it.
            if (listed) @compileError(name ++ " is declared in c_atomic.zig; remove it from api-unbound.txt");
            count += 1;
        } else if (@hasDecl(c, name)) {
            if (listed) @compileError(name ++ " is translated; remove it from api-unbound.txt");
            if (@typeInfo(@TypeOf(@field(c, name))) != .@"fn")
                @compileError(name ++ " is not translated as a function");
            count += 1;
        } else if (!listed) {
            @compileError(name ++ " is in the API baseline but not in the Zig C module; " ++
                "include its header in src/cwist.h or list it in api-unbound.txt");
        }
    }
    return count;
}

test "every baseline function is translated or listed as unbound" {
    const n = comptime checkSection("== functions (") + checkSection("== experimental functions (");
    try std.testing.expect(n > 0);
    std.debug.print("API coverage: {d} baseline functions translated\n", .{n});
}
