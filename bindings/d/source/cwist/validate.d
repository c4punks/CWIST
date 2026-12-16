/**
 * Input validation: binding request data to D structs with rules, strict
 * schema validation (zod) and JSON repair (json_heal).
 */
module cwist.validate;

import cwist.base;
import cwist.c;
import cwist.http : Request, Response;

import std.json : JSONValue;
import std.meta : AliasSeq, staticMap;
import std.string : toStringz;
import std.traits : isIntegral, isSigned, isStaticArray;

// --- Schemas shared by the validator and the healer ---

/// The JSON type a schema field must have.
enum FieldType : cwist_field_type_t
{
    text = CWIST_FIELD_STRING,
    integer = CWIST_FIELD_INT,
    floating = CWIST_FIELD_FLOAT,
    boolean = CWIST_FIELD_BOOL,
    object = CWIST_FIELD_OBJECT,
    array = CWIST_FIELD_ARRAY,
}

/// One field of a `Schema`. `aliases` are other names the healer renames to `name`.
struct SchemaField
{
    string name;
    FieldType type;
    bool required;
    string[] aliases;
}

/**
 * A set of field descriptors for `zodValidate`, `zodParse`, `jsonHeal`,
 * `schemaAlign` and the database helpers. Immutable after construction, so
 * one schema may be used from several threads. The C descriptor lives as
 * long as this object; C keeps no reference after a call returns.
 */
final class Schema
{
    private cwist_schema_t c;
    private cwist_schema_field_t[] fields;

    /// Builds the schema. Throws for a name with a NUL byte or more aliases than C can hold.
    this(const(SchemaField)[] items...) @trusted
    {
        if (items.length > int.max)
            throw new CwistException("too many schema fields");
        fields = new cwist_schema_field_t[items.length];
        foreach (i, ref item; items)
        {
            if (item.name.length == 0)
                throw new CwistException("a schema field needs a name");
            if (item.aliases.length >= fields[i].aliases.length)
                throw new CwistException("too many aliases for one schema field");
            fields[i].name = cz(item.name);
            foreach (j, a; item.aliases)
                fields[i].aliases[j] = cz(a);
            fields[i].type = item.type;
            fields[i].required = item.required;
        }
        c.fields = fields.ptr;
        c.field_count = cast(int) fields.length;
    }

    /// The C descriptor, valid while this object is alive.
    const(cwist_schema_t)* ptr() const @trusted pure nothrow @nogc
    {
        return &c;
    }

    /// Number of fields.
    size_t length() const @safe pure nothrow @nogc
    {
        return fields.length;
    }
}

private const(cwist_schema_t)* rawSchema(const Schema s) @safe pure nothrow @nogc
{
    return s is null ? null : s.ptr;
}

// --- Strict validation ---

/// One validation failure.
struct FieldError
{
    string field;
    string message;
}

/// The outcome of `zodValidate` or `zodParse`.
struct ZodResult
{
    /// True when every check passed.
    bool valid;
    /// The failures, in the order C reported them (at most 32).
    FieldError[] errors;
    private cwist_zod_result_t* raw;

    /// Writes the failures to stderr (`cwist_zod_print_errors`).
    void print() @trusted
    {
        if (raw !is null)
            cwist_zod_print_errors(raw);
    }
}

private ZodResult zodResult(cwist_zod_result_t* r) @system
{
    ZodResult z;
    z.raw = r;
    z.valid = r.valid;
    foreach (i; 0 .. r.error_count)
        z.errors ~= FieldError(cstr(r.errors[i].field.ptr).idup, cstr(r.errors[i].message.ptr).idup);
    return z;
}

/**
 * Checks a JSON object against `schema`: required fields present, declared
 * types exact. Nothing is coerced.
 */
ZodResult zodValidate(JSONValue json, const Schema schema) @trusted
{
    if (schema is null)
        throw new CwistException("a schema is required");
    auto node = toCJson(json);
    scope (exit)
        cJSON_Delete(node);
    auto r = new cwist_zod_result_t;
    *r = cwist_zod_validate(node, cast(cwist_schema_t*) schema.ptr);
    return zodResult(r);
}

/// Parses `text` and validates it in one step. `parsed` is set only when the result is valid.
ZodResult zodParse(scope const(char)[] text, const Schema schema, out JSONValue parsed) @trusted
{
    if (schema is null)
        throw new CwistException("a schema is required");
    cJSON* node;
    auto r = new cwist_zod_result_t;
    *r = cwist_zod_parse(cz(text), cast(cwist_schema_t*) schema.ptr, &node);
    scope (exit)
        cJSON_Delete(node);
    auto z = zodResult(r);
    if (z.valid && node !is null)
        parsed = fromCJson(node);
    else
        z.valid = false;
    return z;
}

// --- Repair ---

/**
 * Last-resort recovery (for example a model call), run only when the
 * built-in repairs fail. Returns the recovered JSON text, or null. A thrown
 * exception counts as null.
 */
alias DeepRecovery = string delegate(const(char)[] broken);

/// Settings of `jsonHeal`.
struct HealOptions
{
    /// Minimum confidence (0 to 1) to accept a repair.
    double threshold = 0.8;
    /// Schema for renaming aliased fields and coercing types (optional).
    Schema schema;
    /// Optional last-resort recovery.
    DeepRecovery deepRecovery;
}

/// The outcome of `jsonHeal`.
struct Healed
{
    /// The repaired JSON text; null when repair failed.
    string json;
    /// True when the input was changed.
    bool healed;
    /// Repair level reached: 0 none, 1 syntax, 2 schema, 3 deep recovery.
    int level;
    /// Estimated confidence (0 to 1).
    double confidence;
    /// What was changed, in words.
    string log;

    /// True when there is a result.
    bool ok() const @safe pure nothrow @nogc
    {
        return json !is null;
    }
}

private extern (C) char* deepRecoveryTrampoline(const(char)* broken, const(cwist_schema_t)* schema, void* userdata) nothrow
{
    import core.stdc.stdlib : malloc;
    import core.stdc.string : memcpy;

    try
    {
        auto fn = cast(DeepRecovery*) userdata;
        auto text = (*fn)(cstr(broken));
        if (text is null)
            return null;
        // C releases the result with free(): it must come from malloc.
        auto p = cast(char*) malloc(text.length + 1);
        if (p is null)
            return null;
        if (text.length)
            memcpy(p, text.ptr, text.length);
        p[text.length] = 0;
        return p;
    }
    catch (Throwable)
        return null;
}

/// Fills a C heal configuration; `fn` must stay in place for as long as `cfg` is used.
package void fillHealConfig(ref cwist_heal_config_t cfg, ref const HealOptions opts, DeepRecovery* fn) @system
{
    cfg.threshold = opts.threshold;
    cfg.schema = cast(typeof(cfg.schema)) rawSchema(opts.schema);
    if (opts.deepRecovery !is null)
    {
        *fn = opts.deepRecovery;
        cfg.sllm_fn = cast(typeof(cfg.sllm_fn))&deepRecoveryTrampoline;
        cfg.sllm_userdata = fn;
    }
}

/**
 * Repairs possibly broken JSON text: syntax fixes first, then schema
 * alignment, then `deepRecovery`. Valid input comes back unchanged
 * (`healed` false) unless the schema renames or coerces something.
 */
Healed jsonHeal(scope const(char)[] text, HealOptions opts = HealOptions.init) @trusted
{
    auto input = cz(text);
    auto cfg = zeroed!cwist_heal_config_t();
    DeepRecovery fn;
    fillHealConfig(cfg, opts, &fn);
    auto r = new cwist_heal_result_t;
    *r = cwist_json_heal(input, &cfg);
    scope (exit)
        cwist_heal_result_free(r);
    Healed h;
    h.json = r.json is null ? null : cstr(r.json).idup;
    h.healed = r.healed;
    h.level = r.level;
    h.confidence = r.confidence;
    h.log = cstr(r.log.ptr).idup;
    return h;
}

/**
 * Renames aliased fields of `obj` to their canonical names and coerces
 * mismatched types, in place. Returns the number of fields changed; `log`
 * describes them. Throws when `obj` is not an object.
 */
int schemaAlign(ref JSONValue obj, const Schema schema, out string log) @trusted
{
    if (schema is null)
        throw new CwistException("a schema is required");
    auto node = toCJson(obj);
    scope (exit)
        cJSON_Delete(node);
    char[512] buf = 0;
    const n = cwist_json_schema_align(node, cast(cwist_schema_t*) schema.ptr, buf.ptr, buf.length);
    if (n < 0)
        throw new CwistException("cwist_json_schema_align failed");
    log = cstr(buf.ptr).idup;
    obj = fromCJson(node);
    return n;
}

/// `schemaAlign` without the change log.
int schemaAlign(ref JSONValue obj, const Schema schema) @safe
{
    string log;
    return schemaAlign(obj, schema, log);
}

// --- Binding request data to structs ---

/// The field must be present and non-empty. Use as `@Required` or `@Required("message")`.
struct Required
{
    string message;
}

/// Minimum length in code points.
struct MinLen
{
    size_t n;
    string message;
}

/// Maximum length in code points.
struct MaxLen
{
    size_t n;
    string message;
}

/// Minimum numeric value.
struct Min
{
    real value;
    string message;
}

/// Maximum numeric value.
struct Max
{
    real value;
    string message;
}

/// The whole value must match a POSIX extended regular expression.
struct Pattern
{
    string regex;
    string message;
}

/// The value must look like an email address. Use as `@Email` or `@Email("message")`.
struct Email
{
    string message;
}

/// The value must satisfy `pred`, a function `bool(const(char)[] value)`. A throwing predicate rejects.
struct Check(alias pred)
{
    string message;
}

/// The key to read from the payload when it differs from the member name.
struct Key
{
    string name;
}

private extern (C) bool checkTrampoline(alias pred)(const(char)* value, size_t len, void* ctx) nothrow
{
    try
        return pred(value is null ? null : value[0 .. len]);
    catch (Throwable)
        return false;
}

private template Slot(F)
{
    static if (is(F == string))
        alias Slot = cwist_sstring*;
    else static if (is(F == JSONValue))
        alias Slot = cJSON*;
    else static if (is(F == bool) || is(F == float) || is(F == double) || (isIntegral!F && !is(F == enum)))
        alias Slot = F;
    else static if (is(F == char[N], size_t N))
        alias Slot = F;
    else
        static assert(false, "cannot bind a field of type " ~ F.stringof
                ~ " (use bool, an integer, float, double, string, char[N] or JSONValue)");
}

private struct Shadow(T)
{
    staticMap!(Slot, typeof(T.tupleof)) slots;
}

private cwist_bind_field_type_t bindType(F)()
{
    static if (is(F == string))
        return CWIST_BIND_SSTRING;
    else static if (is(F == JSONValue))
        return CWIST_BIND_JSON_OBJECT;
    else static if (is(F == bool))
        return CWIST_BIND_BOOL;
    else static if (is(F == float))
        return CWIST_BIND_FLOAT;
    else static if (is(F == double))
        return CWIST_BIND_DOUBLE;
    else static if (isStaticArray!F)
        return CWIST_BIND_STRING;
    else static if (isSigned!F)
        return CWIST_BIND_INT;
    else
        return CWIST_BIND_UINT;
}

private const(char)* optMessage(string m) @trusted
{
    return m.length ? cz(m) : null;
}

private cwist_bind_rule_t rule(cwist_bind_rule_type_t type, string message) @trusted
{
    auto r = zeroed!cwist_bind_rule_t();
    r.type = type;
    r.error_message = optMessage(message);
    return r;
}

private cwist_bind_rule_t[] rulesOf(T, size_t i)() @trusted
{
    cwist_bind_rule_t[] rules;
    static foreach (uda; __traits(getAttributes, T.tupleof[i]))
    {
        {
            static if (is(uda == Required))
                rules ~= rule(CWIST_BIND_RULE_REQUIRED, null);
            else static if (is(uda == Email))
                rules ~= rule(CWIST_BIND_RULE_EMAIL, null);
            else static if (is(uda == Check!pred, alias pred))
            {
                auto r = rule(CWIST_BIND_RULE_CUSTOM, null);
                r.u.custom.fn = cast(typeof(r.u.custom.fn))&checkTrampoline!pred;
                rules ~= r;
            }
            else static if (is(typeof(uda) == Required))
                rules ~= rule(CWIST_BIND_RULE_REQUIRED, uda.message);
            else static if (is(typeof(uda) == Email))
                rules ~= rule(CWIST_BIND_RULE_EMAIL, uda.message);
            else static if (is(typeof(uda) == MinLen))
            {
                auto r = rule(CWIST_BIND_RULE_MIN_LEN, uda.message);
                r.u.min_len = uda.n;
                rules ~= r;
            }
            else static if (is(typeof(uda) == MaxLen))
            {
                auto r = rule(CWIST_BIND_RULE_MAX_LEN, uda.message);
                r.u.max_len = uda.n;
                rules ~= r;
            }
            else static if (is(typeof(uda) == Min))
            {
                auto r = rule(CWIST_BIND_RULE_MIN_VAL, uda.message);
                r.u.min_val = uda.value;
                rules ~= r;
            }
            else static if (is(typeof(uda) == Max))
            {
                auto r = rule(CWIST_BIND_RULE_MAX_VAL, uda.message);
                r.u.max_val = uda.value;
                rules ~= r;
            }
            else static if (is(typeof(uda) == Pattern))
            {
                auto r = rule(CWIST_BIND_RULE_REGEX, uda.message);
                r.u.pattern = cz(uda.regex);
                rules ~= r;
            }
            else static if (is(typeof(uda) == Check!pred, alias pred))
            {
                auto r = rule(CWIST_BIND_RULE_CUSTOM, uda.message);
                r.u.custom.fn = cast(typeof(r.u.custom.fn))&checkTrampoline!pred;
                rules ~= r;
            }
        }
    }
    // The terminating entry C requires.
    auto end = zeroed!cwist_bind_rule_t();
    end.type = cast(cwist_bind_rule_type_t)-1;
    rules ~= end;
    return rules;
}

private string keyOf(T, size_t i)()
{
    string key = __traits(identifier, T.tupleof[i]);
    static foreach (uda; __traits(getAttributes, T.tupleof[i]))
    {
        static if (is(typeof(uda) == Key))
            key = uda.name;
    }
    return key;
}

/// The outcome of a bind call. Converts to bool (`if (req.bindJson(v))`).
struct BindOutcome
{
    /// True when every field passed and the struct was filled.
    bool ok;
    /// Per-field failures (at most 32).
    FieldError[] errors;
    private cwist_bind_result_t* raw;

    bool opCast(B : bool)() const @safe pure nothrow @nogc
    {
        return ok;
    }

    /// Answers 400 with `{"success":false,"errors":[{"field":...,"message":...}]}`.
    void writeError(Response res) @trusted
    {
        if (raw is null)
            throw new CwistException("no bind result to report");
        cwist_bind_write_error_response(res.raw, raw);
    }
}

private enum Source
{
    json,
    form,
    query,
    jsonOr400,
    queryOr400,
}

private BindOutcome bindImpl(T)(Source source, Request req, cwist_http_response* res, out T value) @trusted
        if (is(T == struct))
{
    alias Fields = typeof(T.tupleof);
    auto sh = zeroed!(Shadow!T)();
    scope (exit)
    {
        static foreach (i, F; Fields)
        {
            static if (is(F == string))
            {
                if (sh.slots[i] !is null)
                    cwist_sstring_destroy(sh.slots[i]);
            }
            else static if (is(F == JSONValue))
                cJSON_Delete(sh.slots[i]);
        }
    }
    auto fields = new cwist_bind_field_t[Fields.length];
    static foreach (i, F; Fields)
    {
        {
            static if (is(F == string))
            {
                sh.slots[i] = cwist_sstring_create();
                if (sh.slots[i] is null)
                    throw new CwistException("cwist_sstring_create failed");
            }
            auto rules = rulesOf!(T, i)();
            fields[i].json_key = cz(keyOf!(T, i)());
            fields[i].target_type = bindType!F();
            fields[i].target_offset = Shadow!T.tupleof[i].offsetof;
            fields[i].target_size = Slot!F.sizeof;
            fields[i].rules = rules.ptr;
            fields[i].rule_count = rules.length; // the terminator included
        }
    }
    auto schema = zeroed!cwist_bind_schema_t();
    schema.fields = fields.ptr;
    schema.field_count = fields.length;
    schema.struct_size = (Shadow!T).sizeof;

    BindOutcome o;
    final switch (source)
    {
    case Source.json:
        o.raw = new cwist_bind_result_t;
        o.ok = cwist_app_req_bind_json(req.raw, &schema, &sh, o.raw);
        break;
    case Source.form:
        o.raw = new cwist_bind_result_t;
        o.ok = cwist_app_req_bind_form(req.raw, &schema, &sh, o.raw);
        break;
    case Source.query:
        o.raw = new cwist_bind_result_t;
        o.ok = cwist_app_req_bind_query(req.raw, &schema, &sh, o.raw);
        break;
    case Source.jsonOr400:
        o.ok = cwist_app_req_bind_json_or_400(req.raw, res, &schema, &sh);
        break;
    case Source.queryOr400:
        o.ok = cwist_app_req_bind_query_or_400(req.raw, res, &schema, &sh);
        break;
    }
    if (o.raw !is null)
    {
        foreach (i; 0 .. o.raw.error_count)
            o.errors ~= FieldError(cstr(o.raw.errors[i].key.ptr).idup, cstr(o.raw.errors[i].message.ptr).idup);
    }
    if (o.ok)
    {
        T filled;
        static foreach (i, F; Fields)
        {
            static if (is(F == string))
                filled.tupleof[i] = sh.slots[i].data is null ? "" : view(sh.slots[i].data,
                        cwist_sstring_get_size(sh.slots[i])).idup;
            else static if (is(F == JSONValue))
                filled.tupleof[i] = fromCJson(sh.slots[i]);
            else
                filled.tupleof[i] = sh.slots[i];
        }
        value = filled;
    }
    return o;
}

/**
 * Fills `value` from the JSON body according to the struct's members and
 * their rule attributes. Members may be bool, integers, float, double,
 * string, char[N] (NUL-terminated, truncated to fit) or JSONValue (a nested
 * object or array). `value` is left at its initial state on failure.
 */
BindOutcome bindJson(T)(Request req, out T value) if (is(T == struct))
{
    return bindImpl!T(Source.json, req, null, value);
}

/// `bindJson` for an `application/x-www-form-urlencoded` body.
BindOutcome bindForm(T)(Request req, out T value) if (is(T == struct))
{
    return bindImpl!T(Source.form, req, null, value);
}

/// `bindJson` for the URL query string.
BindOutcome bindQuery(T)(Request req, out T value) if (is(T == struct))
{
    return bindImpl!T(Source.query, req, null, value);
}

/// `bindJson` that prepares the 400 response itself on failure. Returns true on success.
bool bindJsonOr400(T)(Request req, Response res, out T value) if (is(T == struct))
{
    return bindImpl!T(Source.jsonOr400, req, res.raw, value).ok;
}

/// `bindQuery` that prepares the 400 response itself on failure. Returns true on success.
bool bindQueryOr400(T)(Request req, Response res, out T value) if (is(T == struct))
{
    return bindImpl!T(Source.queryOr400, req, res.raw, value).ok;
}

version (unittest)
{
    private bool evenLength(const(char)[] v)
    {
        if (v == "boom")
            throw new Exception("predicate failed");
        return v.length % 2 == 0;
    }

    private struct Signup
    {
        @Required @Email("not an address") string email;
        @Min(18) @Max(120) int age;
        @Key("display_name") @MinLen(2) @MaxLen(8) char[16] name;
        @Pattern("[a-z]+[0-9]?") string slug;
        @(Check!evenLength("odd length")) string code;
        bool news;
        double score;
        ubyte level;
        JSONValue extra;
    }
}

unittest
{
    import cwist.http : OwnedRequest, OwnedResponse;
    import std.algorithm.searching : canFind;
    import std.json : parseJSON;

    // Schema, strict validation.
    auto schema = new Schema(SchemaField("user_id", FieldType.integer, true, ["userId", "uid"]),
            SchemaField("name", FieldType.text, true), SchemaField("active", FieldType.boolean, false, ["is_active"]));
    assert(schema.length == 3 && schema.ptr.field_count == 3);
    assert(throws({ new Schema(SchemaField("a\0b", FieldType.text)); }));
    assert(throws({ new Schema(SchemaField("", FieldType.text)); }));
    assert(throws({ new Schema(SchemaField("a", FieldType.text, false, ["1", "2", "3", "4", "5", "6", "7", "8"])); }));

    auto good = zodValidate(parseJSON(`{"user_id":7,"name":"Ada"}`), schema);
    assert(good.valid && good.errors.length == 0);
    auto bad = zodValidate(parseJSON(`{"user_id":"7"}`), schema);
    assert(!bad.valid && bad.errors.length == 2, bad.errors.length == 0 ? "" : bad.errors[0].message);
    assert(bad.errors.canFind!(e => e.field == "name") && bad.errors.canFind!(e => e.field == "user_id"));
    JSONValue parsed;
    assert(zodParse(`{"user_id":1,"name":"x","active":true}`, schema, parsed).valid && parsed["user_id"].integer == 1);
    JSONValue none;
    assert(!zodParse(`{"user_id":1`, schema, none).valid && none.isNull);
    assert(!zodParse(`{"name":"x"}`, schema, none).valid && none.isNull);
    assert(throws({ zodValidate(parseJSON(`{}`), null); }));

    // Repair.
    auto same = jsonHeal(`{"a":1}`);
    assert(same.ok && !same.healed && same.json == `{"a":1}`);
    auto fixed = jsonHeal("{\"a\":1, // note\n\"b\":[1,2,],}");
    assert(fixed.ok && fixed.healed && fixed.level == 1 && parseJSON(fixed.json)["b"].array.length == 2, fixed.log);
    auto aligned = jsonHeal(`{"userId":"42","name":"Ada","is_active":"true"}`, HealOptions(0.5, schema));
    assert(aligned.ok && aligned.level == 2, aligned.log);
    auto doc = parseJSON(aligned.json);
    assert(doc["user_id"].integer == 42 && doc["active"].boolean && aligned.log.length > 0);
    int asked;
    auto deep = jsonHeal("not json at all", HealOptions(0.5, null, (const(char)[] broken) {
            asked++;
            assert(broken == "not json at all");
            return `{"recovered":true}`;
        }));
    assert(asked == 1 && deep.ok && deep.level == 3 && parseJSON(deep.json)["recovered"].boolean, deep.log);
    auto lost = jsonHeal("not json at all", HealOptions(0.5, null, delegate string(const(char)[] broken) {
            throw new Exception("model down");
        }));
    assert(!lost.ok && lost.json is null);
    assert(!jsonHeal("not json at all").ok);
    assert(throws({ jsonHeal("a\0b"); }));

    auto loose = parseJSON(`{"uid":"5","name":"n"}`);
    string log;
    assert(schemaAlign(loose, schema, log) == 2 && loose["user_id"].integer == 5 && log.length > 0, log);
    assert(schemaAlign(loose, schema) == 0);
    auto arr = parseJSON(`[1]`);
    assert(throws({ schemaAlign(arr, schema); }));

    // Binding.
    static OwnedRequest make(string target, string contentType, string content)
    {
        import std.conv : to;

        return OwnedRequest.parse("POST " ~ target ~ " HTTP/1.1\r\nHost: x\r\nContent-Type: " ~ contentType
                ~ "\r\nContent-Length: " ~ content.length.to!string ~ "\r\n\r\n" ~ content);
    }

    static string text(ref OwnedResponse r)
    {
        return cast(string) r.body.idup;
    }

    auto res = OwnedResponse.create();
    auto req = make("/", "application/json", `{"email":"ada@example.org","age":36,"display_name":"Ada","slug":"abc1",`
            ~ `"code":"ab","news":true,"score":1.5,"level":200,"extra":{"k":[1,2]}}`);
    Signup s;
    auto ok = req.bindJson(s);
    assert(ok.ok && ok.errors.length == 0 && cast(bool) ok, ok.errors.length ? ok.errors[0].message : "");
    assert(s.email == "ada@example.org" && s.age == 36 && s.name[0 .. 4] == "Ada\0" && s.slug == "abc1" && s.code == "ab");
    assert(s.news && s.score == 1.5 && s.level == 200 && s.extra["k"].array.length == 2);

    auto req2 = make("/", "application/json", `{"email":"nope","age":7,"display_name":"A","slug":"ABC","code":"abc"}`);
    Signup t;
    t.age = 99;
    auto failed = req2.bindJson(t);
    assert(!failed.ok && t.age == 0 && t.email is null);
    assert(failed.errors.canFind!(e => e.field == "email" && e.message == "not an address"), failed.errors[0].message);
    assert(failed.errors.canFind!(e => e.field == "age") && failed.errors.canFind!(e => e.field == "display_name"));
    assert(failed.errors.canFind!(e => e.field == "slug") && failed.errors.canFind!(e => e.field == "code"
            && e.message == "odd length"));
    failed.writeError(res);
    assert(res.status == 400 && text(res).canFind(`"success":false`) && text(res).canFind("not an address"), text(res));

    // A throwing predicate rejects the value; a missing required field is reported.
    auto req3 = make("/", "application/json", `{"age":30,"code":"boom"}`);
    auto thrown = req3.bindJson(t);
    assert(!thrown.ok && thrown.errors.canFind!(e => e.field == "code") && thrown.errors.canFind!(e => e.field == "email"));

    auto res2 = OwnedResponse.create();
    assert(!req3.bindJsonOr400(res2, t) && res2.status == 400 && text(res2).canFind("email"));
    auto req4 = make("/", "application/json", `{"email":"a@b.co","age":30,"display_name":"Bo","slug":"x","code":""}`);
    auto res4 = OwnedResponse.create();
    auto probe = req4.bindJson(t);
    assert(probe.ok, probe.errors.length ? probe.errors[0].field ~ ": " ~ probe.errors[0].message : "");
    assert(req4.bindJsonOr400(res4, t) && t.email == "a@b.co" && t.code == "" && t.extra.isNull && !t.news);

    static struct Page
    {
        @Required @Min(1) uint page;
        @MaxLen(5) string sort;
    }

    auto q = make("/list?page=3&sort=name", "text/plain", "");
    Page p;
    assert(q.bindQuery(p).ok && p.page == 3 && p.sort == "name");
    auto res3 = OwnedResponse.create();
    assert(q.bindQueryOr400(res3, p) && p.page == 3);
    auto q2 = make("/list?page=0&sort=toolongvalue", "text/plain", "");
    auto qbad = q2.bindQuery(p);
    assert(!qbad.ok && qbad.errors.length == 2 && p.page == 0);
    assert(!q2.bindQueryOr400(res3, p) && res3.status == 400);

    auto f = make("/", "application/x-www-form-urlencoded", "page=9&sort=a%20b");
    assert(f.bindForm(p).ok && p.page == 9 && p.sort == "a b");
    auto f2 = make("/", "application/x-www-form-urlencoded", "sort=x");
    assert(!f2.bindForm(p).ok);
    BindOutcome empty;
    assert(throws({ empty.writeError(res3); }));
}
