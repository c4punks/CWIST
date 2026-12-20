//! JSON trees (the cJSON values CWIST's GraphQL, livemsg, validation and
//! database interfaces exchange).
//!
//! `Json` owns a tree; `Value` is a read-only view of a node inside a tree
//! someone else owns. cJSON allocates through CWIST's allocator, so text
//! from `print` is a `CwistString`. Not thread safe: a tree belongs to one
//! thread at a time.

const std = @import("std");
const support = @import("support.zig");
const root = @import("cwist.zig");

const c = support.c;
const Error = root.Error;
const CwistString = support.CwistString;

/// A borrowed, read-only node. Valid as long as the tree it belongs to.
pub const Value = struct {
    raw: *const c.cJSON,

    pub const Kind = enum { null, boolean, number, string, array, object, other };

    pub fn fromC(raw: [*c]const c.cJSON) ?Value {
        if (raw == null) return null;
        return .{ .raw = raw };
    }

    pub fn kind(self: Value) Kind {
        const p = self.raw;
        if (c.cJSON_IsNull(p) != 0) return .null;
        if (c.cJSON_IsBool(p) != 0) return .boolean;
        if (c.cJSON_IsNumber(p) != 0) return .number;
        if (c.cJSON_IsString(p) != 0) return .string;
        if (c.cJSON_IsArray(p) != 0) return .array;
        if (c.cJSON_IsObject(p) != 0) return .object;
        return .other;
    }

    /// The text of a string node, else null.
    pub fn string(self: Value) ?[:0]const u8 {
        if (c.cJSON_IsString(self.raw) == 0) return null;
        return support.cString(self.raw.valuestring);
    }

    /// The value of a number node, else null.
    pub fn number(self: Value) ?f64 {
        if (c.cJSON_IsNumber(self.raw) == 0) return null;
        return self.raw.valuedouble;
    }

    /// A number node as an integer, when it holds one that fits `T`.
    pub fn int(self: Value, comptime T: type) ?T {
        const n = self.number() orelse return null;
        if (!std.math.isFinite(n) or n != @trunc(n)) return null;
        const info = @typeInfo(T).int;
        if (info.bits == 0) return if (n == 0) 0 else null;
        // Exclusive power-of-two upper bound avoids f64 rounding maxInt(T)
        // up to 2^63 / 2^64 for i64 / u64.
        const upper_excl: f64 = comptime blk: {
            const exp: usize = if (info.signedness == .signed) info.bits - 1 else info.bits;
            var v: f64 = 1.0;
            for (0..exp) |_| v *= 2.0;
            break :blk v;
        };
        const min_incl: f64 = if (info.signedness == .signed) -upper_excl else 0.0;
        if (n < min_incl or n >= upper_excl) return null;
        return @intFromFloat(n);
    }

    /// The value of a boolean node, else null.
    pub fn boolean(self: Value) ?bool {
        if (c.cJSON_IsBool(self.raw) == 0) return null;
        return c.cJSON_IsTrue(self.raw) != 0;
    }

    pub fn isNull(self: Value) bool {
        return c.cJSON_IsNull(self.raw) != 0;
    }

    /// The member `key` of an object (case sensitive). Null when missing,
    /// when this is not an object, or when `key` holds a NUL.
    pub fn get(self: Value, key: [:0]const u8) ?Value {
        if (support.hasNul(key)) return null;
        return fromC(c.cJSON_GetObjectItemCaseSensitive(self.raw, key.ptr));
    }

    /// Element `index` of an array.
    pub fn at(self: Value, index: usize) ?Value {
        if (index > std.math.maxInt(c_int)) return null;
        return fromC(c.cJSON_GetArrayItem(self.raw, @intCast(index)));
    }

    /// Number of elements of an array or members of an object.
    pub fn len(self: Value) usize {
        const n = c.cJSON_GetArraySize(self.raw);
        return if (n < 0) 0 else @intCast(n);
    }

    pub const Entry = struct {
        /// The member name inside an object, null inside an array.
        key: ?[:0]const u8,
        value: Value,
    };

    pub const Iterator = struct {
        next_node: [*c]const c.cJSON,

        pub fn next(self: *Iterator) ?Entry {
            if (self.next_node == null) return null;
            const node = self.next_node;
            self.next_node = node.*.next;
            return .{ .key = support.cString(node.*.string), .value = .{ .raw = node } };
        }
    };

    /// Walks the elements of an array or the members of an object.
    pub fn iterator(self: Value) Iterator {
        const is_container = c.cJSON_IsArray(self.raw) != 0 or c.cJSON_IsObject(self.raw) != 0;
        return .{ .next_node = if (is_container) self.raw.child else null };
    }

    /// Serializes the node. Owned by the caller.
    pub fn print(self: Value, pretty: bool) Error!CwistString {
        const text = if (pretty) c.cJSON_Print(self.raw) else c.cJSON_PrintUnformatted(self.raw);
        return CwistString.take(text) orelse error.NoMemory;
    }

    /// A deep copy the caller owns.
    pub fn dupe(self: Value) Error!Json {
        const copy = c.cJSON_Duplicate(self.raw, 1);
        if (copy == null) return error.NoMemory;
        return .{ .raw = copy };
    }
};

/// An owned JSON tree. `deinit` frees it with all its children; a tree
/// handed to `put`, `append` or to a function documented as taking
/// ownership must not be used or freed afterwards.
pub const Json = struct {
    raw: *c.cJSON,

    /// Takes ownership of a tree returned by C; null for NULL.
    pub fn take(raw: [*c]c.cJSON) ?Json {
        if (raw == null) return null;
        return .{ .raw = raw };
    }

    /// Parses `text`. `error.Rejected` when it is not valid JSON.
    pub fn parse(text: []const u8) Error!Json {
        return take(c.cJSON_ParseWithLength(text.ptr, text.len)) orelse error.Rejected;
    }

    pub fn object() Error!Json {
        return take(c.cJSON_CreateObject()) orelse error.NoMemory;
    }

    pub fn array() Error!Json {
        return take(c.cJSON_CreateArray()) orelse error.NoMemory;
    }

    /// A string node holding a copy of `text`.
    pub fn string(text: [:0]const u8) Error!Json {
        return take(c.cJSON_CreateString(try support.z(text))) orelse error.NoMemory;
    }

    pub fn number(n: f64) Error!Json {
        return take(c.cJSON_CreateNumber(n)) orelse error.NoMemory;
    }

    pub fn boolean(b: bool) Error!Json {
        return take(c.cJSON_CreateBool(@intFromBool(b))) orelse error.NoMemory;
    }

    pub fn @"null"() Error!Json {
        return take(c.cJSON_CreateNull()) orelse error.NoMemory;
    }

    pub fn deinit(self: Json) void {
        c.cJSON_Delete(self.raw);
    }

    /// Gives the tree up to C code that takes ownership of it.
    pub fn release(self: Json) *c.cJSON {
        return self.raw;
    }

    /// A read-only view, valid until the tree is changed or freed.
    pub fn value(self: Json) Value {
        return .{ .raw = self.raw };
    }

    /// Adds `child` to this object under `key`. Takes ownership of
    /// `child`, also when it fails.
    pub fn put(self: Json, key: [:0]const u8, child: Json) Error!void {
        const k = support.z(key) catch |e| {
            child.deinit();
            return e;
        };
        if (c.cJSON_AddItemToObject(self.raw, k, child.raw) == 0) {
            child.deinit();
            return error.NoMemory;
        }
    }

    /// Appends `child` to this array. Takes ownership of `child`, also
    /// when it fails.
    pub fn append(self: Json, child: Json) Error!void {
        if (c.cJSON_AddItemToArray(self.raw, child.raw) == 0) {
            child.deinit();
            return error.NoMemory;
        }
    }

    pub fn putString(self: Json, key: [:0]const u8, text: [:0]const u8) Error!void {
        return self.put(key, try string(text));
    }

    pub fn putNumber(self: Json, key: [:0]const u8, n: f64) Error!void {
        return self.put(key, try number(n));
    }

    pub fn putBool(self: Json, key: [:0]const u8, b: bool) Error!void {
        return self.put(key, try boolean(b));
    }

    pub fn putNull(self: Json, key: [:0]const u8) Error!void {
        return self.put(key, try @"null"());
    }

    /// Serializes the tree. Owned by the caller.
    pub fn print(self: Json, pretty: bool) Error!CwistString {
        return self.value().print(pretty);
    }
};
