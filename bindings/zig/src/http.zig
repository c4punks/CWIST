//! HTTP building blocks next to `Request` and `Response`: CWIST strings,
//! query maps, cookies, multipart bodies, the JSON builder, header lists,
//! parsed requests, arenas, SSE streams and the date helpers.

const std = @import("std");
const support = @import("support.zig");
const root = @import("cwist.zig");

const c = support.c;
const Error = root.Error;
const consume = support.consume;
const cString = support.cString;
const z = support.z;
const zOpt = support.zOpt;

pub const CwistString = support.CwistString;

/// A CWIST string (`cwist_sstring`): a growable byte buffer that stays NUL
/// terminated.
///
/// Ownership: a value from `init`, `substr` or a function documented as
/// returning an owned string is released with `deinit`. A value from
/// `view` or `initInPlace` wraps storage owned elsewhere. Not thread safe.
pub const SString = struct {
    raw: *c.cwist_sstring,

    /// Creates an empty string on CWIST's heap.
    pub fn init() Error!SString {
        const raw = c.cwist_sstring_create();
        if (raw == null) return error.NoMemory;
        return .{ .raw = raw };
    }

    /// Creates a string holding a copy of `bytes`.
    pub fn initFrom(bytes_in: []const u8) Error!SString {
        const self = try init();
        errdefer self.deinit();
        try self.assign(bytes_in);
        return self;
    }

    /// Initializes caller-owned storage in place. With `escaped`, the
    /// string's own `append` hook HTML-escapes what it appends. `deinit`
    /// then frees the contents only; `storage` must outlive the value.
    pub fn initInPlace(storage: *c.cwist_sstring, escaped: bool) Error!SString {
        const err = if (escaped) c.cwist_sstring_init_escaped(storage) else c.cwist_sstring_init(storage);
        if (!consume(err)) return error.Rejected;
        return .{ .raw = storage };
    }

    /// Wraps a string CWIST owns (for example a response body). Do not
    /// `deinit` a view.
    pub fn view(raw: *c.cwist_sstring) SString {
        return .{ .raw = raw };
    }

    /// Takes ownership of a string returned by C; null for NULL.
    pub fn take(raw: [*c]c.cwist_sstring) ?SString {
        if (raw == null) return null;
        return .{ .raw = raw };
    }

    /// Frees the contents, and the object when CWIST allocated it.
    pub fn deinit(self: SString) void {
        c.cwist_sstring_destroy(self.raw);
    }

    /// The contents, valid until the string is changed or destroyed.
    pub fn bytes(self: SString) []const u8 {
        return support.sstringBytes(self.raw);
    }

    /// The length in bytes.
    pub fn len(self: SString) usize {
        return c.cwist_sstring_get_size(self.raw);
    }

    /// Replaces the contents with a copy of `data` (binary safe).
    pub fn assign(self: SString, data: []const u8) Error!void {
        if (!consume(c.cwist_sstring_assign_len(self.raw, data.ptr, data.len))) return error.NoMemory;
    }

    /// Replaces the contents with a copy of a C string.
    pub fn assignZ(self: SString, data: [:0]const u8) Error!void {
        if (!consume(c.cwist_sstring_assign(self.raw, try z(data)))) return error.NoMemory;
    }

    /// Appends a copy of `data` (binary safe).
    pub fn append(self: SString, data: []const u8) Error!void {
        if (!consume(c.cwist_sstring_append_len(self.raw, data.ptr, data.len))) return error.NoMemory;
    }

    /// Appends a C string.
    pub fn appendZ(self: SString, data: [:0]const u8) Error!void {
        if (!consume(c.cwist_sstring_append(self.raw, try z(data)))) return error.NoMemory;
    }

    /// Appends `data` with `& < > " '` replaced by HTML entities.
    pub fn appendEscaped(self: SString, data: [:0]const u8) Error!void {
        if (!consume(c.cwist_sstring_append_escaped(self.raw, try z(data)))) return error.NoMemory;
    }

    /// Appends the contents of `other`.
    pub fn appendString(self: SString, other: SString) Error!void {
        if (!consume(c.cwist_sstring_append_sstring(self.raw, other.raw))) return error.NoMemory;
    }

    /// Appends the contents of `other`, HTML-escaped.
    pub fn appendStringEscaped(self: SString, other: SString) Error!void {
        if (!consume(c.cwist_sstring_append_sstring_escaped(self.raw, other.raw))) return error.NoMemory;
    }

    /// Points the string at `data` without copying. `data` must outlive the
    /// string or its next change; the first change copies it to the heap.
    pub fn borrow(self: SString, data: [:0]const u8) Error!void {
        if (!consume(c.cwist_sstring_borrow(self.raw, data.ptr, data.len))) return error.Rejected;
    }

    /// Takes over `buf` without copying; the string frees it from then on,
    /// so `buf` must not be used or freed by the caller afterwards.
    pub fn adopt(self: SString, buf: CwistString) Error!void {
        if (!consume(c.cwist_sstring_adopt_len(self.raw, buf.ptr, buf.len))) {
            buf.deinit();
            return error.Rejected;
        }
    }

    /// Takes over `base` and views `length` bytes at `offset` in it.
    /// `offset + length` must not exceed `base.len`, so the NUL slot stays
    /// inside the allocation. `base` is consumed, also on failure.
    pub fn adoptRegion(self: SString, base: CwistString, offset: usize, length: usize) Error!void {
        if (offset > base.len or length > base.len - offset) {
            base.deinit();
            return error.Rejected;
        }
        if (!consume(c.cwist_sstring_adopt_region(self.raw, base.ptr, offset, length))) {
            base.deinit();
            return error.Rejected;
        }
    }

    /// Removes leading whitespace.
    pub fn trimLeft(self: SString) Error!void {
        if (!consume(c.cwist_sstring_ltrim(self.raw))) return error.Rejected;
    }

    /// Removes trailing whitespace.
    pub fn trimRight(self: SString) Error!void {
        if (!consume(c.cwist_sstring_rtrim(self.raw))) return error.Rejected;
    }

    /// Removes whitespace at both ends.
    pub fn trim(self: SString) Error!void {
        if (!consume(c.cwist_sstring_trim(self.raw))) return error.Rejected;
    }

    /// Changes the buffer size. Shrinking below the current length needs
    /// `truncate`, otherwise it is an error and nothing changes.
    pub fn resize(self: SString, size: usize, truncate: bool) Error!void {
        if (!consume(c.cwist_sstring_change_size(self.raw, size, truncate))) return error.Rejected;
    }

    /// Copies the text from byte `location` to the end into `out` and
    /// returns it. `error.BufferTooSmall` when `out` cannot hold it plus a
    /// NUL.
    pub fn tail(self: SString, location: usize, out: []u8) Error![]u8 {
        const size = self.len();
        if (location >= size) return error.Rejected;
        if (out.len < size - location + 1) return error.BufferTooSmall;
        const loc = std.math.cast(c_int, location) orelse return error.Rejected;
        if (!consume(c.cwist_sstring_seek(self.raw, out.ptr, loc))) return error.Rejected;
        return std.mem.sliceTo(out, 0);
    }

    /// Copies the text (up to its first NUL) into `out` and returns it.
    pub fn copyTo(self: SString, out: []u8) Error![]u8 {
        if (out.len < self.len() + 1) return error.BufferTooSmall;
        if (!consume(c.cwist_sstring_copy(self.raw, out.ptr))) return error.Rejected;
        return std.mem.sliceTo(out, 0);
    }

    /// Replaces the contents with a copy of `other`.
    pub fn copyFrom(self: SString, other: SString) Error!void {
        if (!consume(c.cwist_sstring_copy_sstring(self.raw, other.raw))) return error.NoMemory;
    }

    /// `strcmp`-style comparison with a C string.
    pub fn compareZ(self: SString, other: [:0]const u8) std.math.Order {
        return std.math.order(c.cwist_sstring_compare(self.raw, other.ptr), 0);
    }

    /// `strcmp`-style comparison with another string.
    pub fn compare(self: SString, other: SString) std.math.Order {
        return std.math.order(c.cwist_sstring_compare_sstring(self.raw, other.raw), 0);
    }

    /// A new owned string with up to `length` bytes from `start`; null when
    /// `start` is past the end or memory ran out.
    pub fn substr(self: SString, start: usize, length: usize) ?SString {
        const s = std.math.cast(c_int, start) orelse return null;
        const n = std.math.cast(c_int, length) orelse std.math.maxInt(c_int);
        return take(c.cwist_sstring_substr(self.raw, s, n));
    }
};

/// A request-scoped bump allocator (`cwist_arena_t`). Everything allocated
/// from it is released by `deinit`; objects created "in" the arena must be
/// destroyed before it. Not thread safe.
pub const Arena = struct {
    raw: *c.cwist_arena_t,

    /// `generation_bytes` 0 selects CWIST's default (8 KiB).
    pub fn init(generation_bytes: usize) Error!Arena {
        const raw = c.cwist_arena_create(generation_bytes);
        if (raw == null) return error.NoMemory;
        return .{ .raw = raw.? };
    }

    pub fn deinit(self: Arena) void {
        c.cwist_arena_destroy(self.raw);
    }

    /// `size` uninitialized bytes, or null when the arena is full (fall
    /// back to another allocator then).
    pub fn alloc(self: Arena, size: usize) ?[]u8 {
        const p = c.cwist_arena_alloc(self.raw, size) orelse return null;
        return @as([*]u8, @ptrCast(p))[0..size];
    }

    /// Whether `ptr` points into this arena's buffer.
    pub fn owns(self: Arena, ptr: *const anyopaque) bool {
        return c.cwist_arena_owns(self.raw, ptr);
    }
};

/// A string map with unique keys, as CWIST uses for query strings, path
/// parameters, cookies and flash messages.
///
/// Ownership: `init` and `initInArena` return a map the caller destroys
/// with `deinit`; `view` wraps a map CWIST owns (valid for the handler
/// call). Values returned by `get` are borrowed until the key is changed
/// or the map is destroyed. Not thread safe.
pub const QueryMap = struct {
    raw: *c.cwist_query_map,

    pub fn init() Error!QueryMap {
        const raw = c.cwist_query_map_create();
        if (raw == null) return error.NoMemory;
        return .{ .raw = raw };
    }

    /// A map whose storage comes from `arena`; destroy it before the arena.
    pub fn initInArena(arena: Arena) Error!QueryMap {
        const raw = c.cwist_query_map_create_in_arena(arena.raw);
        if (raw == null) return error.NoMemory;
        return .{ .raw = raw };
    }

    /// Wraps a map owned by CWIST; do not `deinit` it.
    pub fn view(raw: *c.cwist_query_map) QueryMap {
        return .{ .raw = raw };
    }

    pub fn deinit(self: QueryMap) void {
        c.cwist_query_map_destroy(self.raw);
    }

    /// Parses "a=1&b=2" into the map (percent-decoded). Fails on an
    /// encoded NUL (`%00`) or when memory runs out.
    pub fn parse(self: QueryMap, raw_query: [:0]const u8) Error!void {
        if (c.cwist_query_map_parse_checked(self.raw, try z(raw_query)) != 0) return error.Rejected;
    }

    /// Like `parse`, but skips what it cannot decode instead of failing.
    pub fn parseLossy(self: QueryMap, raw_query: [:0]const u8) Error!void {
        c.cwist_query_map_parse(self.raw, try z(raw_query));
    }

    /// Removes every entry.
    pub fn clear(self: QueryMap) void {
        c.cwist_query_map_clear(self.raw);
    }

    /// The value of `key`, or null. A key with an interior NUL is never
    /// present.
    pub fn get(self: QueryMap, key: [:0]const u8) ?[:0]const u8 {
        if (support.hasNul(key)) return null;
        return cString(c.cwist_query_map_get(self.raw, key.ptr));
    }

    /// Retrieves all values stored for `key` in parse order, writing up to
    /// `min(out.len, 64)` borrowed slices into `out` and returning the total
    /// number of values stored for `key` (which may exceed `out.len`).
    /// A key with an interior NUL returns 0.
    pub fn getAll(self: QueryMap, key: [:0]const u8, out: [][:0]const u8) usize {
        if (support.hasNul(key)) return 0;
        if (out.len == 0) {
            return c.cwist_query_map_get_all(self.raw, key.ptr, null, 0);
        }
        var buf: [64][*c]const u8 = undefined;
        const cap = @min(out.len, buf.len);
        const total = c.cwist_query_map_get_all(self.raw, key.ptr, &buf, cap);
        const written = @min(total, cap);
        for (buf[0..written], 0..) |p, i| {
            out[i] = cString(p) orelse "";
        }
        return total;
    }

    /// Sets `key` to a copy of `value`, replacing an earlier value.
    pub fn set(self: QueryMap, key: [:0]const u8, value: [:0]const u8) Error!void {
        c.cwist_query_map_set(self.raw, try z(key), try z(value));
    }

    /// Removes `key` if present.
    pub fn delete(self: QueryMap, key: [:0]const u8) void {
        if (support.hasNul(key)) return;
        c.cwist_query_map_delete(self.raw, key.ptr);
    }

    /// The number of entries.
    pub fn count(self: QueryMap) usize {
        return self.raw.count;
    }

    /// Calls `visit(context, key, value)` for every entry, in no
    /// particular order. The map must not be changed during the walk.
    pub fn each(
        self: QueryMap,
        context: anytype,
        comptime visit: fn (@TypeOf(context), []const u8, []const u8) void,
    ) void {
        const Context = @TypeOf(context);
        const Visitor = struct {
            fn call(key: [*c]const u8, value: [*c]const u8, ctx: ?*anyopaque) callconv(.c) void {
                visit(support.ctxCast(Context, ctx), cString(key) orelse "", cString(value) orelse "");
            }
        };
        c.cwist_query_map_foreach(self.raw, &Visitor.call, support.ctxPtr(context));
    }
};

/// `SameSite` attribute of a cookie.
pub const SameSite = enum {
    strict,
    lax,
    none,

    fn toC(self: SameSite) [*c]const u8 {
        return switch (self) {
            .strict => "Strict",
            .lax => "Lax",
            .none => "None",
        };
    }
};

/// Attributes of a `Set-Cookie` header. The strings are read during the
/// call only.
pub const CookieOptions = struct {
    path: ?[:0]const u8 = null,
    domain: ?[:0]const u8 = null,
    /// Seconds for `Max-Age`; null omits the attribute.
    max_age_seconds: ?u31 = null,
    http_only: bool = false,
    secure: bool = false,
    same_site: ?SameSite = null,

    pub fn toC(self: CookieOptions) Error!c.cwist_cookie_options {
        var opts = std.mem.zeroes(c.cwist_cookie_options);
        opts.path = try zOpt(self.path);
        opts.domain = try zOpt(self.domain);
        opts.max_age_seconds = if (self.max_age_seconds) |s| s else 0;
        opts.http_only = self.http_only;
        opts.secure = self.secure;
        opts.same_site = if (self.same_site) |s| s.toC() else null;
        return opts;
    }
};

/// The cookies of one `Cookie` header, parsed into an owned map.
pub const Cookies = struct {
    map: QueryMap,

    /// Parses a `Cookie` header value ("a=1; b=2"). Values are
    /// percent-decoded; the first occurrence of a name wins. A null header
    /// gives an empty set.
    pub fn parse(header: ?[:0]const u8) Error!Cookies {
        const map = try QueryMap.init();
        errdefer map.deinit();
        c.cwist_cookie_parse(map.raw, try zOpt(header));
        return .{ .map = map };
    }

    pub fn deinit(self: Cookies) void {
        self.map.deinit();
    }

    /// The value of cookie `name`, borrowed until `deinit`.
    pub fn get(self: Cookies, name: [:0]const u8) ?[:0]const u8 {
        if (support.hasNul(name)) return null;
        return cString(c.cwist_cookie_get(self.map.raw, name.ptr));
    }
};

/// Percent-encodes `value` for use as a cookie value. The result is owned
/// by the caller.
pub fn cookieEncode(value: [:0]const u8) Error!CwistString {
    return CwistString.take(c.cwist_cookie_encode(try z(value))) orelse error.NoMemory;
}

/// Percent-decodes a cookie value into `out`. Fails when `out` is too
/// small or the value decodes to a NUL byte.
pub fn cookieDecode(in: [:0]const u8, out: []u8) Error![]u8 {
    const n = c.cwist_cookie_decode(try z(in), out.ptr, out.len);
    if (n < 0) return error.Rejected;
    return out[0..@intCast(n)];
}

/// A parsed `multipart/form-data` body, owned by the caller.
pub const Multipart = struct {
    raw: *c.cwist_multipart_result,

    /// One part. The slices are borrowed until `Multipart.deinit`.
    pub const Field = struct {
        name: []const u8,
        /// Null for a plain (non-file) field.
        filename: ?[]const u8,
        content_type: ?[]const u8,
        /// The part body; may be binary.
        data: []const u8,
    };

    pub const Iterator = struct {
        node: [*c]c.cwist_multipart_field,

        pub fn next(self: *Iterator) ?Field {
            if (self.node == null) return null;
            const f = self.node.*;
            self.node = f.next;
            return .{
                .name = cString(f.name) orelse "",
                .filename = cString(f.filename),
                .content_type = cString(f.content_type),
                .data = if (f.data == null) "" else f.data[0..f.data_len],
            };
        }
    };

    /// Parses `body` with `boundary` (without the leading hyphens). Fails
    /// on malformed input.
    pub fn parse(body: []const u8, boundary_text: [:0]const u8) Error!Multipart {
        const raw = c.cwist_multipart_parse(body.ptr, body.len, try z(boundary_text));
        if (raw == null) return error.Rejected;
        return .{ .raw = raw };
    }

    pub fn deinit(self: Multipart) void {
        c.cwist_multipart_result_destroy(self.raw);
    }

    pub fn fields(self: Multipart) Iterator {
        return .{ .node = self.raw.fields };
    }

    /// The boundary parameter of a `Content-Type` value, owned by the
    /// caller, or null when there is none.
    pub fn boundary(content_type: [:0]const u8) ?CwistString {
        if (support.hasNul(content_type)) return null;
        return CwistString.take(c.cwist_multipart_extract_boundary(content_type.ptr));
    }
};

/// Builds a JSON document as text. Keys and string values are escaped by
/// CWIST. A failed append (out of memory) makes `raw` return null, so a
/// truncated document is never returned. Owned by the caller; not thread
/// safe.
pub const JsonBuilder = struct {
    raw_builder: *c.cwist_json_builder,

    pub fn init() Error!JsonBuilder {
        const b = c.cwist_json_builder_create();
        if (b == null) return error.NoMemory;
        return .{ .raw_builder = b };
    }

    pub fn deinit(self: JsonBuilder) void {
        c.cwist_json_builder_destroy(self.raw_builder);
    }

    /// Begins an object: the document root, an array element, or with
    /// `key` a member of the current object.
    pub fn beginObject(self: JsonBuilder, key: ?[:0]const u8) Error!void {
        if (key) |k| {
            c.cwist_json_begin_object_key(self.raw_builder, try z(k));
        } else {
            c.cwist_json_begin_object(self.raw_builder);
        }
    }

    pub fn endObject(self: JsonBuilder) void {
        c.cwist_json_end_object(self.raw_builder);
    }

    /// Begins an array; `key` is null inside another array or at the root.
    pub fn beginArray(self: JsonBuilder, key: ?[:0]const u8) Error!void {
        c.cwist_json_begin_array(self.raw_builder, try zOpt(key));
    }

    pub fn endArray(self: JsonBuilder) void {
        c.cwist_json_end_array(self.raw_builder);
    }

    pub fn addString(self: JsonBuilder, key: ?[:0]const u8, value: [:0]const u8) Error!void {
        c.cwist_json_add_string(self.raw_builder, try zOpt(key), try z(value));
    }

    pub fn addInt(self: JsonBuilder, key: ?[:0]const u8, value: i32) Error!void {
        c.cwist_json_add_int(self.raw_builder, try zOpt(key), value);
    }

    pub fn addInt64(self: JsonBuilder, key: ?[:0]const u8, value: i64) Error!void {
        if (!consume(c.cwist_json_add_int64(self.raw_builder, try zOpt(key), value))) return error.Rejected;
    }

    pub fn addUint64(self: JsonBuilder, key: ?[:0]const u8, value: u64) Error!void {
        if (!consume(c.cwist_json_add_uint64(self.raw_builder, try zOpt(key), value))) return error.Rejected;
    }

    pub fn addDouble(self: JsonBuilder, key: ?[:0]const u8, value: f64) Error!void {
        if (!consume(c.cwist_json_add_double(self.raw_builder, try zOpt(key), value))) return error.Rejected;
    }

    pub fn addBool(self: JsonBuilder, key: ?[:0]const u8, value: bool) Error!void {
        c.cwist_json_add_bool(self.raw_builder, try zOpt(key), value);
    }

    pub fn addNull(self: JsonBuilder, key: ?[:0]const u8) Error!void {
        c.cwist_json_add_null(self.raw_builder, try zOpt(key));
    }

    /// Appends a pre-formatted JSON value without escaping.
    pub fn addRaw(self: JsonBuilder, key: ?[:0]const u8, raw_json: [:0]const u8) Error!void {
        if (!consume(c.cwist_json_add_raw(self.raw_builder, try zOpt(key), try z(raw_json)))) return error.Rejected;
    }

    /// The document so far, borrowed until the next call on the builder;
    /// null when an append failed.
    pub fn raw(self: JsonBuilder) ?[:0]const u8 {
        const p = c.cwist_json_get_raw(self.raw_builder);
        if (p == null) return null;
        return std.mem.span(@as([*:0]const u8, @ptrCast(p)));
    }
};

/// A standalone header list, for code that builds headers outside a
/// request or response. Owned by the caller; not thread safe.
pub const HeaderList = struct {
    head: [*c]c.cwist_http_header_node = null,

    pub fn deinit(self: *HeaderList) void {
        c.cwist_http_header_free_all(self.head);
        self.head = null;
    }

    /// Adds a header (both strings are copied). Names or values with CR or
    /// LF are rejected.
    pub fn add(self: *HeaderList, name: [:0]const u8, value: [:0]const u8) Error!void {
        if (!consume(c.cwist_http_header_add(&self.head, try z(name), try z(value)))) return error.Header;
    }

    /// The first value of `name` (case-insensitive), borrowed until the
    /// list changes.
    pub fn get(self: *const HeaderList, name: [:0]const u8) ?[:0]const u8 {
        if (support.hasNul(name)) return null;
        return cString(c.cwist_http_header_get(self.head, name.ptr));
    }

    /// Removes every header named `name`; returns how many.
    pub fn remove(self: *HeaderList, name: [:0]const u8) usize {
        if (support.hasNul(name)) return 0;
        return c.cwist_http_header_remove(&self.head, name.ptr);
    }
};

/// A request parsed from bytes, owned by the caller: for tools and tests
/// that need a `Request` without a server.
pub const OwnedRequest = struct {
    raw: *c.cwist_http_request,

    /// An empty request.
    pub fn init() Error!OwnedRequest {
        const raw = c.cwist_http_request_create();
        if (raw == null) return error.NoMemory;
        return .{ .raw = raw };
    }

    /// Parses a complete HTTP/1.x request (the body may be binary).
    pub fn parse(bytes: []const u8) Error!OwnedRequest {
        const raw = c.cwist_http_parse_request_len(bytes.ptr, bytes.len);
        if (raw == null) return error.Rejected;
        return .{ .raw = raw };
    }

    /// Parses a NUL-terminated request text.
    pub fn parseZ(text: [:0]const u8) Error!OwnedRequest {
        const raw = c.cwist_http_parse_request(try z(text));
        if (raw == null) return error.Rejected;
        return .{ .raw = raw };
    }

    pub fn deinit(self: OwnedRequest) void {
        c.cwist_http_request_destroy(self.raw);
    }

    /// The request as handlers see it, valid until `deinit`.
    pub fn request(self: OwnedRequest) root.Request {
        return .{ .raw = self.raw };
    }
};

/// One Server-Sent Event. Null fields are left out. The strings are read
/// during the call only.
pub const SseEvent = struct {
    event: ?[:0]const u8 = null,
    id: ?[:0]const u8 = null,
    /// Reconnection delay for the client in milliseconds.
    retry_ms: ?u31 = null,
    data: ?[:0]const u8 = null,

    pub fn toC(self: SseEvent) Error!c.cwist_sse_event_t {
        return .{
            .event = try zOpt(self.event),
            .id = try zOpt(self.id),
            .retry_ms = if (self.retry_ms) |r| r else -1,
            .data = try zOpt(self.data),
        };
    }
};

/// A live SSE connection taken over from a handler (cleartext HTTP/1.x
/// only). It may outlive the handler and be used from any thread: sends
/// are serialized by CWIST. `close` closes the socket and frees the
/// stream; call it exactly once and do not use the stream afterwards.
pub const SseStream = struct {
    raw: *c.cwist_sse_stream_t,

    /// Sends the response head now and takes over the connection. Null on
    /// HTTPS, HTTP/2 and HTTP/3 requests, during in-memory dispatch, or
    /// when the head could not be sent; the handler then answers normally.
    /// After success the handler must not write the response.
    pub fn open(req: root.Request) ?SseStream {
        const raw = c.cwist_sse_stream_open(req.raw) orelse return null;
        return .{ .raw = raw };
    }

    /// Sends one event. Fails once the peer is gone.
    pub fn send(self: SseStream, event: SseEvent) Error!void {
        const ev = try event.toC();
        if (!consume(c.cwist_sse_stream_write(self.raw, &ev))) return error.Closed;
    }

    /// Sends `data` as an event with an optional name.
    pub fn sendData(self: SseStream, name: ?[:0]const u8, data: [:0]const u8) Error!void {
        if (!consume(c.cwist_sse_stream_send(self.raw, try zOpt(name), null, -1, try z(data)))) return error.Closed;
    }

    /// Sends a comment line (a keep-alive that clients ignore).
    pub fn comment(self: SseStream, text: [:0]const u8) Error!void {
        if (!consume(c.cwist_sse_stream_comment(self.raw, try z(text)))) return error.Closed;
    }

    pub fn close(self: SseStream) void {
        c.cwist_sse_stream_close(self.raw);
    }
};

/// The reason phrase of a status code ("Not Found"), or null for a code
/// CWIST does not know.
pub fn statusReason(status: u16) ?[:0]const u8 {
    return cString(c.cwist_http_status_reason(status));
}

/// Formats a Unix time as an HTTP-date into `buf` (30 bytes are enough).
pub fn formatDate(unix_seconds: i64, buf: []u8) Error![]const u8 {
    if (buf.len < 30) return error.BufferTooSmall;
    buf[0] = 0;
    c.cwist_http_format_date(@intCast(unix_seconds), buf.ptr, buf.len);
    return std.mem.sliceTo(buf, 0);
}

/// Parses an HTTP-date; null when it is not one.
pub fn parseDate(text: [:0]const u8) ?i64 {
    if (support.hasNul(text)) return null;
    const t = c.cwist_http_parse_date(text.ptr);
    if (t == -1) return null;
    return @intCast(t);
}

/// The canonical name of a method ("GET").
pub fn methodName(method: root.Method) []const u8 {
    const m = method.toC() orelse c.CWIST_HTTP_UNKNOWN;
    return cString(c.cwist_http_method_to_string(m)) orelse "UNKNOWN";
}

/// The method named by `text` (case-sensitive, as on the wire).
pub fn parseMethod(text: []const u8) root.Method {
    return root.Method.fromC(c.cwist_http_string_to_method_len(text.ptr, text.len));
}

/// `parseMethod` for a NUL-terminated string.
pub fn parseMethodZ(text: [:0]const u8) root.Method {
    return root.Method.fromC(c.cwist_http_string_to_method(text.ptr));
}

/// Counters of the running server, readable from any thread.
pub const ServerStats = struct {
    /// Live connections on the reactor path.
    inflight: i64,
    /// Pipelined continuations dropped because the reactor queue was full.
    continuations_shed: i64,
    /// Whether TCP_CORK coalescing is active (`CWIST_USE_TCP_CORK=1`).
    tcp_cork: bool,
};

pub fn serverStats() ServerStats {
    return .{
        .inflight = c.cwist_http_inflight_count(),
        .continuations_shed = c.cwist_http_continuation_shed_count(),
        .tcp_cork = c.cwist_tcp_cork_enabled(),
    };
}

/// Reads and parses one HTTP/1.x request from `fd`, preserving any
/// pipelined trailing bytes in `buf[0..buf_len.*]`.
pub fn receiveRequest(
    fd: c_int,
    buf: []u8,
    buf_len: *usize,
    err_out: ?*c.cwist_http_parse_error_t,
) ?OwnedRequest {
    var err_local: c.cwist_http_parse_error_t = c.CWIST_HTTP_PARSE_EOF;
    const err_ptr: [*c]c.cwist_http_parse_error_t = if (err_out) |p| p else &err_local;
    const raw = c.cwist_http_receive_request(fd, buf.ptr, buf.len, buf_len, err_ptr);
    if (raw == null) return null;
    return .{ .raw = raw };
}

/// Serializes and sends an HTTP/1.x response on `fd`.
pub fn sendResponse(fd: c_int, res: root.Response) Error!void {
    if (!consume(c.cwist_http_send_response(fd, res.raw))) return error.Rejected;
}

/// Sends only the HTTP/1.x status line and headers of `res` on `fd` (HEAD).
pub fn sendResponseHead(fd: c_int, res: root.Response) Error!void {
    if (!consume(c.cwist_http_send_response_head(fd, res.raw))) return error.Rejected;
}

/// Sends a minimal HTTP/1.x error response (`Connection: close`) on `fd`.
pub fn sendErrorResponse(fd: c_int, status: u16, msg: ?[:0]const u8) Error!void {
    c.cwist_http_send_error_response(fd, @intCast(status), try zOpt(msg));
}

/// Returns the peer IP address string for an accepted socket `fd`, or null.
pub fn clientIpFromFd(fd: c_int) ?SString {
    return SString.take(c.cwist_get_client_ip_from_fd(fd));
}

/// Creates a bound, listening IPv4 TCP socket on `address:port`.
pub fn listenIpv4(address: [:0]const u8, port: u16, backlog: u16) Error!c_int {
    var addr: c.struct_sockaddr_in = std.mem.zeroes(c.struct_sockaddr_in);
    const fd = c.cwist_make_socket_ipv4(&addr, try z(address), port, backlog);
    if (fd < 0) return error.Rejected;
    return fd;
}

/// Creates a bound, listening dual-stack IPv6 TCP socket on `address:port`.
pub fn listenDual(address: [:0]const u8, port: u16, backlog: u16) Error!c_int {
    var addr: c.struct_sockaddr_in6 = std.mem.zeroes(c.struct_sockaddr_in6);
    const fd = c.cwist_make_socket_dual(&addr, try z(address), port, backlog);
    if (fd < 0) return error.Rejected;
    return fd;
}
