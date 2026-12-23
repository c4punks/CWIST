/**
 * JSON text construction (`cwist_json_builder`).
 */
module cwist.json;

import cwist.base;
import cwist.c;

/**
 * Builds a JSON document as text. Owns the C builder; not copyable. Keys and
 * string values are escaped by CWIST. Not thread-safe.
 *
 * ---
 * auto jb = JsonBuilder.create();
 * jb.beginObject().add("message", "Hello").add("code", 200).endObject();
 * string json = jb.toString(); // {"message":"Hello","code":200}
 * ---
 */
struct JsonBuilder
{
    private cwist_json_builder* raw;

    @disable this(this);

    static JsonBuilder create() @trusted
    {
        JsonBuilder b;
        b.raw = cwist_json_builder_create();
        if (b.raw is null)
            throw new CwistException("cwist_json_builder_create failed");
        return b;
    }

    ~this() @trusted
    {
        if (raw !is null)
        {
            cwist_json_builder_destroy(raw);
            raw = null;
        }
    }

    cwist_json_builder* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    /// Begins an object; with `key`, as the value of that member.
    ref JsonBuilder beginObject(scope const(char)[] key = null) return @trusted
    {
        if (key is null)
            cwist_json_begin_object(raw);
        else
            cwist_json_begin_object_key(raw, cz(key));
        return this;
    }

    ref JsonBuilder endObject() return @trusted
    {
        cwist_json_end_object(raw);
        return this;
    }

    /// Begins an array; `key` null begins a bare array.
    ref JsonBuilder beginArray(scope const(char)[] key = null) return @trusted
    {
        cwist_json_begin_array(raw, czOpt(key));
        return this;
    }

    ref JsonBuilder endArray() return @trusted
    {
        cwist_json_end_array(raw);
        return this;
    }

    /// Adds a string member (`key` null adds a bare value inside an array).
    ref JsonBuilder add(scope const(char)[] key, scope const(char)[] value) return @trusted
    {
        cwist_json_add_string(raw, czOpt(key), cz(value));
        return this;
    }

    ref JsonBuilder add(scope const(char)[] key, int value) return @trusted
    {
        cwist_json_add_int(raw, czOpt(key), value);
        return this;
    }

    /// Adds a signed 64-bit integer value.
    ref JsonBuilder add(scope const(char)[] key, long value) return @trusted
    {
        check(cwist_json_add_int64(raw, czOpt(key), value), "cwist_json_add_int64 failed");
        return this;
    }

    /// Adds an unsigned 64-bit integer value.
    ref JsonBuilder add(scope const(char)[] key, ulong value) return @trusted
    {
        check(cwist_json_add_uint64(raw, czOpt(key), value), "cwist_json_add_uint64 failed");
        return this;
    }

    /// Adds a finite IEEE-754 double value. Rejects NaN and infinity.
    ref JsonBuilder add(scope const(char)[] key, double value) return @trusted
    {
        check(cwist_json_add_double(raw, czOpt(key), value), "cwist_json_add_double failed");
        return this;
    }

    ref JsonBuilder add(scope const(char)[] key, bool value) return @trusted
    {
        cwist_json_add_bool(raw, czOpt(key), value);
        return this;
    }

    ref JsonBuilder addNull(scope const(char)[] key) return @trusted
    {
        cwist_json_add_null(raw, czOpt(key));
        return this;
    }

    /// Adds a pre-serialized raw JSON value verbatim.
    ref JsonBuilder addRaw(scope const(char)[] key, scope const(char)[] rawJson) return @trusted
    {
        check(cwist_json_add_raw(raw, czOpt(key), cz(rawJson)), "cwist_json_add_raw failed");
        return this;
    }

    /// The document so far, copied. Throws when an append failed.
    string toString() @trusted
    {
        auto p = cwist_json_get_raw(raw);
        if (p is null)
            throw new CwistException("JSON builder is in a failed state");
        return cstr(p).idup;
    }
}

unittest
{
    auto jb = JsonBuilder.create();
    jb.beginObject().add("message", "He said \"hi\"").add("code", 200).add("ok", true).addNull("none");
    jb.add("i64", -9_007_199_254_740_993L).add("u64", 18_446_744_073_709_551_615UL).add("pi", 3.5);
    jb.addRaw("meta", `{"v":1}`);
    jb.beginObject("user").add("name", "alice").endObject();
    jb.beginArray("tags").add(null, "a").add(null, 2).endArray();
    jb.endObject();
    assert(jb.toString() == `{"message":"He said \"hi\"","code":200,"ok":true,"none":null,`
            ~ `"i64":-9007199254740993,"u64":18446744073709551615,"pi":3.5,"meta":{"v":1},`
            ~ `"user":{"name":"alice"},"tags":["a",2]}`, jb.toString());
    import std.exception : assertThrown;

    auto bad = JsonBuilder.create();
    bad.beginObject();
    assertThrown!CwistException(() { bad.add("nan", double.nan); }());
    assertThrown!CwistException(() { bad.addRaw("raw", ""); }());
    assertThrown!CwistException(() { jb.add("k\0", "v"); }());
}
