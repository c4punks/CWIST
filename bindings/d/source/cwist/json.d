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
    jb.beginObject("user").add("name", "alice").endObject();
    jb.beginArray("tags").add(null, "a").add(null, 2).endArray();
    jb.endObject();
    assert(jb.toString() == `{"message":"He said \"hi\"","code":200,"ok":true,"none":null,`
            ~ `"user":{"name":"alice"},"tags":["a",2]}`, jb.toString());
    import std.exception : assertThrown;

    assertThrown!CwistException(() { jb.add("k\0", "v"); }());
}
