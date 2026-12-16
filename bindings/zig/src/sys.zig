//! Small system helpers: the internal log level, memory headroom and the
//! platform job queue.

const std = @import("std");
const support = @import("support.zig");
const root = @import("cwist.zig");

const c = support.c;
const Error = root.Error;
const ctxPtr = support.ctxPtr;
const ctxCast = support.ctxCast;
const checkContext = support.checkContext;

/// CWIST's internal log (stderr). The level is one process-wide value;
/// set it before starting threads.
pub const log = struct {
    pub const Level = enum(c_uint) { none = 0, debug = 1, info = 2, warn = 3, err = 4 };

    /// Reads the level from the `CWIST_LOG_LEVEL` environment variable
    /// (none, debug, info, warn, error). Unknown values change nothing.
    pub fn initFromEnv() void {
        c.cwist_log_init();
    }

    pub fn level() Level {
        return std.enums.fromInt(Level, c.g_cwist_log_level) orelse .none;
    }

    pub fn setLevel(new_level: Level) void {
        c.g_cwist_log_level = @backingInt(new_level);
    }

    /// Writes `message` when the level allows it, as the `CWIST_LOG`
    /// macro does. The message is not a format string.
    pub fn write(at: Level, message: [:0]const u8) void {
        const current = c.g_cwist_log_level;
        if (current == 0 or @backingInt(at) < current) return;
        if (support.hasNul(message)) return;
        c.cwist_log_write(@backingInt(at), "%s", message.ptr);
    }
};

/// Available memory in bytes (free plus reclaimable, capped by the cgroup
/// limit on Linux); 0 when it cannot be detected.
pub fn availableRam() u64 {
    return c.cwist_get_available_ram();
}

/// Whether available memory is below `threshold_bytes`.
pub fn isRamCritical(threshold_bytes: u64) bool {
    return c.cwist_is_ram_critical(threshold_bytes);
}

/// The platform job queue (io_uring, kqueue or select). `run` blocks and
/// executes submitted jobs; `submit` and `stop` may be called from any
/// thread. Stop the runners and join their threads before `deinit`.
pub const IoQueue = struct {
    raw: *c.cwist_io_queue,

    pub fn init(capacity: usize) Error!IoQueue {
        return .{ .raw = c.cwist_io_queue_create(capacity) orelse return error.NoMemory };
    }

    pub fn deinit(self: IoQueue) void {
        c.cwist_io_queue_destroy(self.raw);
    }

    /// Queues `func(context)`. The context is borrowed until the job has
    /// run. `error.Rejected` when the queue is full.
    pub fn submit(self: IoQueue, context: anytype, comptime func: anytype) Error!void {
        const Context = @TypeOf(context);
        checkContext(Context);
        const T = struct {
            fn call(arg: ?*anyopaque) callconv(.c) void {
                if (Context != void and arg == null) return;
                func(ctxCast(Context, arg));
            }
        };
        if (!c.cwist_io_queue_submit(self.raw, &T.call, ctxPtr(context))) return error.Rejected;
    }

    /// Processes jobs until `stop`.
    pub fn run(self: IoQueue) void {
        c.cwist_io_queue_run(self.raw);
    }

    pub fn stop(self: IoQueue) void {
        c.cwist_io_queue_stop(self.raw);
    }
};
