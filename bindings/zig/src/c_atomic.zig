//! Declarations for the CWIST functions translate-c cannot translate,
//! because a parameter has a C11 `_Atomic` type. In `cwist.c` these names
//! are compile errors; use these instead (also as `cwist.c_atomic`).
//! C11 `atomic_bool` and `_Atomic uint32_t` have the size and alignment of
//! `bool` and `uint32_t` on the targets CWIST supports, as do
//! `std.atomic.Value(bool)` and `std.atomic.Value(u32)`.

const std = @import("std");

/// `cwist_release_guard_t` (cwist/core/mem/gc.h).
pub const cwist_release_guard_t = std.atomic.Value(bool);

pub extern fn cwist_release_guard_init(guard: *cwist_release_guard_t) callconv(.c) void;
pub extern fn cwist_release_guard_acquire(guard: *cwist_release_guard_t) callconv(.c) bool;
/// cwist/net/http/writer_fast.h
pub extern fn cwist_sched_p2c_select_worker(worker_loads: [*]const std.atomic.Value(u32), num_workers: u32) callconv(.c) u32;

comptime {
    std.debug.assert(@sizeOf(cwist_release_guard_t) == 1);
    std.debug.assert(@sizeOf(std.atomic.Value(u32)) == 4);
}
