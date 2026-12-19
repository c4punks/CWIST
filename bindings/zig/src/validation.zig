//! Validation and templates: shared JSON schemas, strict validation
//! (`zod`), JSON repair (`heal`), binding request data into structs
//! (`Bind`) and the template engine (`template`).

const std = @import("std");
const support = @import("support.zig");
const root = @import("cwist.zig");
const http = @import("http.zig");
const json = @import("json.zig");

const c = support.c;
const Error = root.Error;
const z = support.z;
const zOpt = support.zOpt;
const ctxPtr = support.ctxPtr;
const ctxCast = support.ctxCast;
const checkContext = support.checkContext;
const Json = json.Json;
const Value = json.Value;
const SString = http.SString;

fn comptimeZ(comptime text: []const u8) [*:0]const u8 {
    if (std.mem.indexOfScalar(u8, text, 0) != null) @compileError("interior NUL in \"" ++ text ++ "\"");
    const copy: [text.len:0]u8 = (text ++ "\x00")[0..text.len :0].*;
    const S = struct {
        const stored = copy;
    };
    return &S.stored;
}

fn fixedText(buf: []const u8) []const u8 {
    return buf[0 .. std.mem.indexOfScalar(u8, buf, 0) orelse buf.len];
}

/// One field of a JSON schema, used by `zod`, `heal` and the strict
/// database helpers.
pub const Field = struct {
    name: []const u8,
    kind: Kind,
    required: bool = false,
    /// Up to 7 other names that `heal` renames to `name`.
    aliases: []const []const u8 = &.{},

    pub const Kind = enum { string, int, float, boolean, object, array };
};

/// A schema handle. It points at constant data and may be shared between
/// threads.
pub const Schema = *const c.cwist_schema_t;

/// Builds a schema at compile time.
pub fn schema(comptime fields: []const Field) Schema {
    const S = struct {
        const list: [fields.len]c.cwist_schema_field_t = blk: {
            var out: [fields.len]c.cwist_schema_field_t = undefined;
            for (fields, 0..) |f, i| {
                if (f.aliases.len >= c.CWIST_SCHEMA_MAX_ALIASES) @compileError("too many aliases for " ++ f.name);
                var aliases: [c.CWIST_SCHEMA_MAX_ALIASES][*c]const u8 = @splat(null);
                for (f.aliases, 0..) |a, j| aliases[j] = comptimeZ(a);
                out[i] = .{
                    .name = comptimeZ(f.name),
                    .aliases = aliases,
                    .type = switch (f.kind) {
                        .string => c.CWIST_FIELD_STRING,
                        .int => c.CWIST_FIELD_INT,
                        .float => c.CWIST_FIELD_FLOAT,
                        .boolean => c.CWIST_FIELD_BOOL,
                        .object => c.CWIST_FIELD_OBJECT,
                        .array => c.CWIST_FIELD_ARRAY,
                    },
                    .required = f.required,
                };
            }
            break :blk out;
        };
        const raw: c.cwist_schema_t = .{ .fields = &list, .field_count = fields.len };
    };
    return &S.raw;
}

/// Strict validation: data that does not match the schema is refused,
/// nothing is coerced.
pub const zod = struct {
    /// The outcome of a validation, with up to 32 issues.
    pub const Result = struct {
        raw: c.cwist_zod_result_t,

        pub const Issue = struct { field: []const u8, message: []const u8 };

        pub fn valid(self: *const Result) bool {
            return self.raw.valid;
        }

        pub fn count(self: *const Result) usize {
            return @intCast(@max(0, self.raw.error_count));
        }

        /// Issue `index`; the slices point into this result.
        pub fn issue(self: *const Result, index: usize) ?Issue {
            if (index >= self.count() or index >= self.raw.errors.len) return null;
            const e = &self.raw.errors[index];
            return .{ .field = fixedText(&e.field), .message = fixedText(&e.message) };
        }

        /// Prints the issues to stderr.
        pub fn print(self: *const Result) void {
            c.cwist_zod_print_errors(&self.raw);
        }
    };

    /// Checks that every required field of `with` is present in the
    /// object `value` and that the fields it has are of the declared
    /// type.
    pub fn validate(value: Value, with: Schema) Result {
        return .{ .raw = c.cwist_zod_validate(value.raw, with) };
    }

    /// Parses `text` and validates it. On failure the error is
    /// `error.Rejected` and `result`, when given, holds the issues.
    pub fn parse(text: [:0]const u8, with: Schema, result: ?*Result) Error!Json {
        var out: [*c]c.cJSON = null;
        const r = c.cwist_zod_parse(try z(text), with, &out);
        if (result) |dst| dst.raw = r;
        const tree = Json.take(out);
        if (!r.valid) {
            if (tree) |t| t.deinit();
            return error.Rejected;
        }
        return tree orelse error.Rejected;
    }
};

/// JSON repair in three levels: syntax fixes, schema alignment (renamed
/// fields, coerced types) and an optional recovery function.
pub const heal = struct {
    pub const Options = struct {
        /// Minimum confidence (0 to 1) to accept a repair.
        threshold: f64 = 0.8,
        with: ?Schema = null,
    };

    /// The outcome of a repair. `deinit` frees it.
    pub const Result = struct {
        raw: c.cwist_heal_result_t,

        pub fn deinit(self: *Result) void {
            c.cwist_heal_result_free(&self.raw);
        }

        /// The repaired JSON text; null when the repair failed.
        pub fn text(self: *const Result) ?[:0]const u8 {
            return support.cString(self.raw.json);
        }

        /// Whether anything was changed.
        pub fn healed(self: *const Result) bool {
            return self.raw.healed;
        }

        /// The level that produced the result: 0 none, 1 syntax, 2
        /// schema, 3 recovery function.
        pub fn level(self: *const Result) u8 {
            return @intCast(std.math.clamp(self.raw.level, 0, 3));
        }

        pub fn confidence(self: *const Result) f64 {
            return self.raw.confidence;
        }

        /// A description of the changes.
        pub fn log(self: *const Result) []const u8 {
            return fixedText(&self.raw.log);
        }
    };

    /// A C configuration for `Db.insertHealed`.
    pub fn config(options: Options) c.cwist_heal_config_t {
        return .{ .threshold = options.threshold, .schema = options.with, .sllm_fn = null, .sllm_userdata = null };
    }

    /// Repairs `input`. Valid JSON comes back unchanged, apart from the
    /// schema alignment when a schema is given.
    pub fn run(input: [:0]const u8, options: Options) Error!Result {
        const cfg = config(options);
        return .{ .raw = c.cwist_json_heal(try z(input), &cfg) };
    }

    /// `run` with a recovery function for input the first two levels
    /// cannot repair: `recover(context, broken, out)` appends the
    /// recovered JSON to `out` (a `Recovered`) and returns true, or
    /// returns false. It runs on the calling thread, inside this call.
    /// CWIST gives a recovered text the confidence 0.7: it is accepted
    /// only when `options.threshold` is not above that.
    pub fn runWith(input: [:0]const u8, options: Options, context: anytype, comptime recover: anytype) Error!Result {
        const Context = @TypeOf(context);
        checkContext(Context);
        const T = struct {
            fn call(broken: [*c]const u8, _: [*c]const c.cwist_schema_t, userdata: ?*anyopaque) callconv(.c) [*c]u8 {
                var out: Recovered = .{};
                const ok = recover(ctxCast(Context, userdata), support.cString(broken) orelse "", &out);
                if (!ok or out.failed or out.ptr == null) {
                    std.c.free(out.ptr);
                    return null;
                }
                return out.ptr.?;
            }
        };
        var cfg = config(options);
        cfg.sllm_fn = &T.call;
        cfg.sllm_userdata = ctxPtr(context);
        return .{ .raw = c.cwist_json_heal(try z(input), &cfg) };
    }

    /// The output of a recovery function: text in libc memory, which is
    /// what CWIST frees it with.
    pub const Recovered = struct {
        ptr: ?[*:0]u8 = null,
        len: usize = 0,
        failed: bool = false,

        /// Appends `bytes`. Interior NUL bytes are refused.
        pub fn append(self: *Recovered, bytes: []const u8) void {
            if (self.failed) return;
            if (support.hasNul(bytes)) {
                self.failed = true;
                return;
            }
            const next_len = std.math.add(usize, self.len, bytes.len) catch {
                self.failed = true;
                return;
            };
            const alloc_size = std.math.add(usize, next_len, 1) catch {
                self.failed = true;
                return;
            };
            const grown: [*]u8 = @ptrCast(std.c.realloc(self.ptr, alloc_size) orelse {
                self.failed = true;
                return;
            });
            @memcpy(grown[self.len..][0..bytes.len], bytes);
            self.len = next_len;
            grown[self.len] = 0;
            self.ptr = @ptrCast(grown);
        }
    };

    /// Renames aliased fields of the object `tree` to their schema names
    /// and coerces mismatched types, in place. Returns the number of
    /// fields changed; `log_buf`, when given, receives a NUL-terminated
    /// description.
    pub fn alignSchema(tree: Json, with: Schema, log_buf: ?[]u8) Error!usize {
        const n = c.cwist_json_schema_align(tree.raw, with, if (log_buf) |b| b.ptr else null, if (log_buf) |b| b.len else 0);
        if (n < 0) return error.Rejected;
        return @intCast(n);
    }
};

/// A validation rule of a bound field. Every rule but `required` skips
/// a field that is absent.
pub const Rule = union(enum) {
    /// Present and not empty.
    required,
    /// Lengths count UTF-8 code points.
    min_len: usize,
    max_len: usize,
    min: f64,
    max: f64,
    /// POSIX extended regular expression.
    regex: []const u8,
    email,
    /// A predicate over the field's text. It must not fail or block.
    custom: *const fn ([]const u8) bool,
};

/// The failures of a bind call, up to 32.
pub const BindResult = struct {
    raw: c.cwist_bind_result_t,

    pub const Issue = struct { key: []const u8, message: []const u8 };

    pub fn init() BindResult {
        return .{ .raw = std.mem.zeroes(c.cwist_bind_result_t) };
    }

    pub fn ok(self: *const BindResult) bool {
        return self.raw.ok;
    }

    pub fn count(self: *const BindResult) usize {
        return @min(self.raw.error_count, self.raw.errors.len);
    }

    pub fn issue(self: *const BindResult, index: usize) ?Issue {
        if (index >= self.count()) return null;
        const e = &self.raw.errors[index];
        return .{ .key = fixedText(&e.key), .message = fixedText(&e.message) };
    }

    /// Makes `res` a 400 answer with the body
    /// `{"success":false,"errors":[{"field":...,"message":...}]}`.
    pub fn writeErrorResponse(self: *const BindResult, res: root.Response) void {
        c.cwist_bind_write_error_response(res.raw, &self.raw);
    }
};

/// Binds request data into `T`, an `extern struct`, and validates it.
///
/// Field types: `bool`; signed and unsigned integers of 8 to 64 bits;
/// `f32`, `f64`; `[N]u8` (a NUL-terminated copy, truncated to fit);
/// `?*cwist.c.cwist_sstring` (must point at a string before the call);
/// `?*cwist.c.cJSON` (set to a parsed tree the caller frees with
/// `cJSON_Delete`, for example through `Json.take`).
///
/// `rules` is a struct literal with one optional entry per field name,
/// each a list of `Rule`: `.{ .email = &.{ .required, .email } }`. The
/// source key of a field is its name.
///
/// The bind functions only read the request; they may run wherever the
/// request may be used.
pub fn Bind(comptime T: type, comptime rules: anytype) type {
    const info = @typeInfo(T);
    if (info != .@"struct" or info.@"struct".layout != .@"extern") @compileError("Bind needs an extern struct, not " ++ @typeName(T));
    const field_names = info.@"struct".field_names;
    const field_types = info.@"struct".field_types;
    for (@typeInfo(@TypeOf(rules)).@"struct".field_names) |name| {
        if (!@hasField(T, name)) @compileError("rules name a field that " ++ @typeName(T) ++ " does not have: " ++ name);
    }

    return struct {
        fn targetType(comptime F: type) c.cwist_bind_field_type_t {
            if (F == bool) return c.CWIST_BIND_BOOL;
            if (F == f32) return c.CWIST_BIND_FLOAT;
            if (F == f64) return c.CWIST_BIND_DOUBLE;
            if (F == ?*c.cwist_sstring or F == [*c]c.cwist_sstring) return c.CWIST_BIND_SSTRING;
            if (F == ?*c.cJSON or F == [*c]c.cJSON) return c.CWIST_BIND_JSON_OBJECT;
            switch (@typeInfo(F)) {
                .int => |int| {
                    if (int.bits != 8 and int.bits != 16 and int.bits != 32 and int.bits != 64) @compileError("unsupported integer width in a bound struct");
                    return if (int.signedness == .signed) c.CWIST_BIND_INT else c.CWIST_BIND_UINT;
                },
                .array => |array| if (array.child == u8 and array.len > 0) return c.CWIST_BIND_STRING,
                else => {},
            }
            @compileError("unsupported field type in a bound struct: " ++ @typeName(F));
        }

        fn CustomRule(comptime predicate: *const fn ([]const u8) bool) type {
            return struct {
                fn call(value: [*c]const u8, len: usize, _: ?*anyopaque) callconv(.c) bool {
                    if (value == null) return false;
                    return predicate(value[0..len]);
                }
            };
        }

        fn toRules(comptime name: []const u8) []const Rule {
            if (!@hasField(@TypeOf(rules), name)) return &.{};
            const given = @field(rules, name);
            if (@TypeOf(given) == []const Rule) return given;
            const tuple = switch (@typeInfo(@TypeOf(given))) {
                .pointer => given.*,
                else => given,
            };
            var out: [tuple.len]Rule = undefined;
            for (&out, 0..) |*dst, i| {
                const item = tuple[i];
                dst.* = switch (@typeInfo(@TypeOf(item))) {
                    .@"struct" => |item_info| @unionInit(Rule, item_info.field_names[0], @field(item, item_info.field_names[0])),
                    else => item,
                };
            }
            const final = out;
            return &final;
        }

        fn ruleList(comptime name: []const u8) []const c.cwist_bind_rule_t {
            const list: []const Rule = comptime toRules(name);
            const S = struct {
                const stored: [list.len + 1]c.cwist_bind_rule_t = blk: {
                    var out: [list.len + 1]c.cwist_bind_rule_t = undefined;
                    for (list, 0..) |rule, i| {
                        var raw: c.cwist_bind_rule_t = std.mem.zeroes(c.cwist_bind_rule_t);
                        switch (rule) {
                            .required => raw.type = c.CWIST_BIND_RULE_REQUIRED,
                            .min_len => |n| {
                                raw.type = c.CWIST_BIND_RULE_MIN_LEN;
                                raw.u = .{ .min_len = n };
                            },
                            .max_len => |n| {
                                raw.type = c.CWIST_BIND_RULE_MAX_LEN;
                                raw.u = .{ .max_len = n };
                            },
                            .min => |v| {
                                raw.type = c.CWIST_BIND_RULE_MIN_VAL;
                                raw.u = .{ .min_val = v };
                            },
                            .max => |v| {
                                raw.type = c.CWIST_BIND_RULE_MAX_VAL;
                                raw.u = .{ .max_val = v };
                            },
                            .regex => |pattern| {
                                raw.type = c.CWIST_BIND_RULE_REGEX;
                                raw.u = .{ .pattern = comptimeZ(pattern) };
                            },
                            .email => raw.type = c.CWIST_BIND_RULE_EMAIL,
                            .custom => |predicate| {
                                raw.type = c.CWIST_BIND_RULE_CUSTOM;
                                raw.u = .{ .custom = .{ .@"fn" = &CustomRule(predicate).call, .ctx = null } };
                            },
                        }
                        out[i] = raw;
                    }
                    // The C code stops at a rule of type -1.
                    var end: c.cwist_bind_rule_t = std.mem.zeroes(c.cwist_bind_rule_t);
                    end.type = @bitCast(@as(c_int, -1));
                    out[list.len] = end;
                    break :blk out;
                };
            };
            return S.stored[0..list.len];
        }

        const field_list: [field_names.len]c.cwist_bind_field_t = blk: {
            var out: [field_names.len]c.cwist_bind_field_t = undefined;
            for (field_names, field_types, 0..) |name, F, i| {
                const list = ruleList(name);
                out[i] = .{
                    .json_key = comptimeZ(name),
                    .target_type = targetType(F),
                    .target_offset = @offsetOf(T, name),
                    .target_size = @sizeOf(F),
                    .rules = list.ptr,
                    // The bound must include the end marker.
                    .rule_count = list.len + 1,
                };
            }
            break :blk out;
        };

        /// The C schema, for raw calls.
        pub const c_schema: c.cwist_bind_schema_t = .{ .fields = &field_list, .field_count = field_names.len, .struct_size = @sizeOf(T) };

        /// Binds the JSON body. False with the issues in `result`.
        pub fn fromJson(req: root.Request, out: *T, result: *BindResult) bool {
            return c.cwist_app_req_bind_json(req.raw, &c_schema, out, &result.raw);
        }

        /// Binds an `application/x-www-form-urlencoded` body.
        pub fn fromForm(req: root.Request, out: *T, result: *BindResult) bool {
            return c.cwist_app_req_bind_form(req.raw, &c_schema, out, &result.raw);
        }

        /// Binds the query string.
        pub fn fromQuery(req: root.Request, out: *T, result: *BindResult) bool {
            return c.cwist_app_req_bind_query(req.raw, &c_schema, out, &result.raw);
        }

        /// `fromJson`; on failure `res` is made a 400 answer that lists
        /// the issues, and the handler should return.
        pub fn fromJsonOr400(req: root.Request, res: root.Response, out: *T) bool {
            return c.cwist_app_req_bind_json_or_400(req.raw, res.raw, &c_schema, out);
        }

        /// `fromQuery` with the 400 answer on failure.
        pub fn fromQueryOr400(req: root.Request, res: root.Response, out: *T) bool {
            return c.cwist_app_req_bind_query_or_400(req.raw, res.raw, &c_schema, out);
        }
    };
}

/// The template engine: `{{ key }}` with HTML escaping and filters,
/// `{% if %}`, `{% for %}`, `{% include %}`, `{% extends %}` and blocks.
/// Rendering keeps no shared state and may run on any thread.
pub const template = struct {
    pub const ErrorCode = enum { none, invalid_argument, unclosed_tag, unclosed_block, depth, io, no_memory, forbidden, unknown };

    /// Why a render failed. No setup or cleanup; every diagnostic render
    /// call resets it.
    pub const Diagnostic = struct {
        raw: c.cwist_template_error_t,

        pub fn init() Diagnostic {
            return .{ .raw = std.mem.zeroes(c.cwist_template_error_t) };
        }

        pub fn code(self: *const Diagnostic) ErrorCode {
            return switch (self.raw.code) {
                c.CWIST_TEMPLATE_ERROR_NONE => .none,
                c.CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT => .invalid_argument,
                c.CWIST_TEMPLATE_ERROR_UNCLOSED_TAG => .unclosed_tag,
                c.CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK => .unclosed_block,
                c.CWIST_TEMPLATE_ERROR_DEPTH => .depth,
                c.CWIST_TEMPLATE_ERROR_IO => .io,
                c.CWIST_TEMPLATE_ERROR_NO_MEMORY => .no_memory,
                c.CWIST_TEMPLATE_ERROR_FORBIDDEN => .forbidden,
                else => .unknown,
            };
        }

        /// Zero-based offset in the source `filePath` names (the input
        /// string when that is empty).
        pub fn byteOffset(self: *const Diagnostic) usize {
            return self.raw.byte_offset;
        }

        /// "variable", "control", "if", "for" or "include"; null when no
        /// tag is involved.
        pub fn tagType(self: *const Diagnostic) ?[:0]const u8 {
            return support.cString(self.raw.tag_type);
        }

        pub fn filePath(self: *const Diagnostic) []const u8 {
            return fixedText(&self.raw.file_path);
        }
    };

    fn rawContext(context: ?Value) ?*const c.cJSON {
        return if (context) |v| v.raw else null;
    }

    /// Renders a template string with `context` (a JSON object). The
    /// result is owned by the caller. `diagnostic`, when given, says why
    /// a render failed.
    pub fn render(source: [:0]const u8, context: ?Value, diagnostic: ?*Diagnostic) Error!SString {
        const text = try z(source);
        const out = if (diagnostic) |d|
            c.cwist_template_render_ex(text, rawContext(context), &d.raw)
        else
            c.cwist_template_render(text, rawContext(context));
        return SString.take(out) orelse error.Rejected;
    }

    /// Renders a template file. Includes resolve against the directory of
    /// the including file and are not confined: use `renderFileRooted`
    /// when template names can be influenced from outside.
    pub fn renderFile(path: [:0]const u8, context: ?Value, diagnostic: ?*Diagnostic) Error!SString {
        const file = try z(path);
        const out = if (diagnostic) |d|
            c.cwist_template_render_file_ex(file, rawContext(context), &d.raw)
        else
            c.cwist_template_render_file(file, rawContext(context));
        return SString.take(out) orelse error.Rejected;
    }

    /// `render` with every include resolved against `include_root` and
    /// refused (`forbidden`) when the file lies outside it.
    pub fn renderRooted(source: [:0]const u8, context: ?Value, include_root: [:0]const u8, diagnostic: ?*Diagnostic) Error!SString {
        const out = c.cwist_template_render_rooted(try z(source), rawContext(context), try z(include_root), if (diagnostic) |d| &d.raw else null);
        return SString.take(out) orelse error.Rejected;
    }

    /// `renderFile` with every nested include confined to `include_root`.
    /// `path` itself is opened as given.
    pub fn renderFileRooted(path: [:0]const u8, context: ?Value, include_root: [:0]const u8, diagnostic: ?*Diagnostic) Error!SString {
        const out = c.cwist_template_render_file_rooted(try z(path), rawContext(context), try z(include_root), if (diagnostic) |d| &d.raw else null);
        return SString.take(out) orelse error.Rejected;
    }
};
