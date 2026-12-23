/**
 * Shared pieces of the idiomatic layer: errors, string conversion, callback
 * context boxes, thread registration, the request arena and `SString`.
 *
 * Memory: everything CWIST allocates is released with `cwist_free` or the
 * matching destroy function, never with the D GC or the C runtime `free`.
 */
module cwist.base;

import cwist.c;

import core.memory : GC;
import core.thread : Thread, thread_attachThis, thread_detachInstance, thread_detachThis;
import std.json : JSONValue, parseJSON;

/// Thrown when a CWIST call reports an error.
class CwistException : Exception
{
    this(string msg, string file = __FILE__, size_t line = __LINE__) @safe pure nothrow
    {
        super(msg, file, line);
    }
}

/// True when `err` reports success. Always disposes `err`.
bool succeeded(cwist_error_t err) @trusted nothrow
{
    try
    {
        const ok = cwist_error_is_ok_extern(&err);
        cwist_error_dispose(&err);
        return ok;
    }
    catch (Throwable)
        return false;
}

/**
 * Converts a returned `cwist_error_t` into an exception (and always disposes
 * it). A JSON error payload with an "err" string is appended to the message.
 */
void check(cwist_error_t err, lazy string what) @trusted
{
    scope (exit)
        cwist_error_dispose(&err);
    const ok = cwist_error_is_ok_extern(&err);
    string detail;
    if (!ok && err.errtype == CWIST_ERR_JSON && err.error.err_json !is null)
    {
        auto item = cJSON_GetObjectItemCaseSensitive(err.error.err_json, "err");
        if (item !is null && item.valuestring !is null)
            detail = cstr(item.valuestring).idup;
    }
    if (!ok)
        throw new CwistException(detail.length ? what ~ ": " ~ detail : what);
}

/// Throws `CwistException(what)` unless `ok`.
void enforceCwist(bool ok, lazy string what) @safe
{
    if (!ok)
        throw new CwistException(what);
}

/// HTTP methods, matching `cwist_http_method_t`.
enum Method : cwist_http_method_t
{
    get = CWIST_HTTP_GET,
    post = CWIST_HTTP_POST,
    put = CWIST_HTTP_PUT,
    delete_ = CWIST_HTTP_DELETE,
    patch = CWIST_HTTP_PATCH,
    head = CWIST_HTTP_HEAD,
    options = CWIST_HTTP_OPTIONS,
    connect = CWIST_HTTP_CONNECT,
    unknown = CWIST_HTTP_UNKNOWN,
}

/// An all-zero value of a C struct (ImportC structs have no default initializer).
package T zeroed(T)() @trusted nothrow @nogc
{
    import core.stdc.string : memset;

    T t = void;
    memset(&t, 0, T.sizeof);
    return t;
}

package const(char)[] view(const(char)* p, size_t n) @system nothrow @nogc
{
    return p is null ? null : p[0 .. n];
}

package const(char)[] cstr(const(char)* p) @system nothrow @nogc
{
    import core.stdc.string : strlen;

    return p is null ? null : p[0 .. strlen(p)];
}

/**
 * NUL-terminated copy of `s` for a C parameter. Throws when `s` contains a
 * NUL byte: C would silently truncate it there.
 */
const(char)* cz(scope const(char)[] s) @trusted
{
    import core.stdc.string : memchr;

    if (s.length && memchr(s.ptr, 0, s.length) !is null)
        throw new CwistException("string contains a NUL byte");
    auto copy = new char[s.length + 1];
    copy[0 .. s.length] = s[];
    copy[s.length] = 0;
    return copy.ptr;
}

/// Like `cz`, but a null slice becomes a NULL pointer (optional C strings).
const(char)* czOpt(scope const(char)[] s) @trusted
{
    return s is null ? null : cz(s);
}

/// NULL-terminated-string array for a C `const char *const *` parameter.
package const(char)** czArray(scope const(string)[] items) @trusted
{
    auto c = new const(char)*[items.length + 1];
    foreach (i, o; items)
        c[i] = cz(o);
    return c.ptr;
}

/// Converts a cJSON tree (borrowed, may be NULL) into a `JSONValue`.
package JSONValue fromCJson(const(cJSON)* node) @system
{
    if (node is null)
        return JSONValue(null);
    auto text = cJSON_PrintUnformatted(cast(cJSON*) node);
    if (text is null)
        throw new CwistException("cJSON_PrintUnformatted failed");
    scope (exit)
        cJSON_free(text);
    return parseJSON(cstr(text));
}

/// Builds a cJSON tree from a `JSONValue`; the caller releases it with `cJSON_Delete`.
package cJSON* toCJson(JSONValue value) @system
{
    auto text = value.toString();
    auto node = cJSON_ParseWithLength(text.ptr, text.length);
    if (node is null)
        throw new CwistException("cJSON_Parse failed");
    return node;
}

/// Copies a `cwist_free`-owned C string into the GC and frees the original.
package string takeCString(char* p) @system
{
    if (p is null)
        return null;
    scope (exit)
        cwist_free(p);
    return cstr(p).idup;
}

/// Copies an owned `cwist_sstring` into the GC and destroys the original.
package string takeSString(cwist_sstring* s) @system
{
    if (s is null)
        return null;
    scope (exit)
        cwist_sstring_destroy(s);
    return s.data is null ? "" : s.data[0 .. s.size].idup;
}

// --- GC-rooted boxes passed to C as user context ----------------------------

package struct Box(T)
{
    T fn;
}

/**
 * Moves `fn` into a GC block that is pinned as a root, so C may hold the
 * pointer. `releaseBox` (or `unrootBox`) drops the root again.
 */
package void* rootBox(T)(T fn) @trusted
{
    auto box = new Box!T(fn);
    GC.addRoot(box);
    GC.setAttr(box, GC.BlkAttr.NO_MOVE);
    return box;
}

package extern (C) void releaseBox(void* ctx) nothrow
{
    if (ctx !is null && !GC.inFinalizer())
        GC.removeRoot(ctx);
}

package void unrootBox(void* ctx) nothrow @trusted
{
    if (ctx !is null && !GC.inFinalizer())
        GC.removeRoot(ctx);
}

/**
 * The context boxes one wrapper object handed to C registrations that have
 * no release hook. Kept in C memory so a GC finalizer may walk it.
 */
package struct BoxList
{
    private void** items;
    private size_t count;
    private size_t cap;

    void add(void* box) nothrow @trusted
    {
        import core.stdc.stdlib : realloc;

        if (count == cap)
        {
            if (cap > size_t.max / 2)
                return; // the box stays rooted for the life of the process
            const newCap = cap == 0 ? 4 : cap * 2;
            if (newCap > size_t.max / (void*).sizeof)
                return;
            auto grown = cast(void**) realloc(items, newCap * (void*).sizeof);
            if (grown is null)
                return; // the box stays rooted for the life of the process
            items = grown;
            cap = newCap;
        }
        items[count++] = box;
    }

    /// Drops every root and the list itself.
    void releaseAll() nothrow @trusted
    {
        import core.stdc.stdlib : free;

        if (!GC.inFinalizer())
        {
            foreach (i; 0 .. count)
                unrootBox(items[i]);
        }
        free(items);
        items = null;
        count = 0;
        cap = 0;
    }
}

/*
 * Registers the calling C thread with the D runtime.
 *
 * A thread stays registered until it exits: a pthread key destructor
 * detaches it then. Detaching after every call let a collection on another
 * thread scan a stale thread record and crash under load.
 */
version (Posix)
{
    import core.sys.posix.pthread : pthread_key_t, pthread_key_create, pthread_setspecific;

    private __gshared pthread_key_t detachKey;
    private __gshared bool detachKeyReady;

    // The key holds the thread's Thread object: D thread-local storage may
    // already be gone when key destructors run, so getThis() cannot be used.
    private extern (C) void detachAtExit(void* t) nothrow
    {
        try
            thread_detachInstance(cast(Thread) t);
        catch (Throwable)
        {
        }
    }

    shared static this()
    {
        detachKeyReady = pthread_key_create(&detachKey, &detachAtExit) == 0;
    }
}

package struct ThreadScope
{
    bool attached;

    static ThreadScope enter() nothrow
    {
        ThreadScope s;
        if (Thread.getThis() is null)
        {
            try
            {
                auto t = thread_attachThis();
                version (Posix)
                {
                    // Keep the thread registered; detach when it exits.
                    if (detachKeyReady && pthread_setspecific(detachKey, cast(void*) t) == 0)
                        return s;
                }
                s.attached = true;
            }
            catch (Throwable)
            {
            }
        }
        return s;
    }

    void leave() nothrow
    {
        if (attached)
        {
            try
                thread_detachThis();
            catch (Throwable)
            {
            }
        }
    }
}

version (unittest)
{
    /// Test helper: whether `dg` throws an `E`.
    package bool throws(E = CwistException)(scope void delegate() dg)
    {
        try
            dg();
        catch (E)
            return true;
        return false;
    }
}

// --- Allocation --------------------------------------------------------------

/**
 * Allocates `size` zeroed bytes from the CWIST allocator. The caller owns the
 * block and releases it with `cwistFree` (or hands it to a C function that
 * takes ownership). Throws on allocation failure.
 */
void[] cwistAlloc(size_t size) @trusted
{
    auto p = cwist_alloc(size ? size : 1);
    if (p is null)
        throw new CwistException("cwist_alloc failed");
    return p[0 .. size];
}

/**
 * Copies `s` into a NUL-terminated block owned by the CWIST allocator.
 * Uses `cwist_strndup`, which stops at the first embedded NUL byte.
 */
char* cwistDup(scope const(char)[] s) @trusted
{
    auto p = cwist_strndup(s.length ? s.ptr : "".ptr, s.length);
    if (p is null)
        throw new CwistException("cwist_strndup failed");
    return p;
}

/// Releases a block from the CWIST allocator. NULL is ignored.
void cwistFree(void* p) @system
{
    cwist_free(p);
}

/**
 * A bump arena (one recycled generation buffer). Owns the C arena; not
 * copyable. Everything allocated from it is released together when the arena
 * is destroyed, so no slice from `alloc` may be used afterwards.
 * Not thread-safe: use an arena from one thread.
 */
struct Arena
{
    private cwist_arena_t* raw;

    @disable this(this);

    /// Creates an arena; `generationBytes` 0 selects the default capacity.
    static Arena create(size_t generationBytes = 0) @trusted
    {
        Arena a;
        a.raw = cwist_arena_create(generationBytes);
        if (a.raw is null)
            throw new CwistException("cwist_arena_create failed");
        return a;
    }

    ~this() @trusted
    {
        if (raw !is null)
        {
            cwist_arena_destroy(raw);
            raw = null;
        }
    }

    cwist_arena_t* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    /**
     * Bump-allocates `size` bytes (not zeroed). Returns null when the
     * generation is exhausted; fall back to another allocator then.
     */
    void[] alloc(size_t size) @system
    {
        auto p = cwist_arena_alloc(raw, size);
        return p is null ? null : p[0 .. size];
    }

    /// Whether `p` lies inside this arena's buffer.
    bool owns(const(void)* p) @trusted
    {
        return cwist_arena_owns(raw, p);
    }
}

// --- SString -----------------------------------------------------------------

/**
 * An owned `cwist_sstring`: a growable byte string kept in CWIST memory.
 * Not copyable; destroyed with the struct. Not thread-safe.
 */
struct SString
{
    private cwist_sstring* raw;

    @disable this(this);

    static SString create() @trusted
    {
        SString s;
        s.raw = cwist_sstring_create();
        if (s.raw is null)
            throw new CwistException("cwist_sstring_create failed");
        return s;
    }

    /// A string whose `append(SString)` HTML-escapes what it appends.
    static SString createEscaped() @trusted
    {
        auto s = create();
        // Only switches the append hook: a fresh string owns no buffer yet.
        const owns = s.raw.owns_storage;
        .check(cwist_sstring_init_escaped(s.raw), "cwist_sstring_init_escaped");
        s.raw.owns_storage = owns;
        return s;
    }

    static SString of(scope const(char)[] text) @safe
    {
        auto s = create();
        s.assign(text);
        return s;
    }

    /// Takes ownership of a C string object (destroyed with this struct).
    static SString adoptRaw(cwist_sstring* p) @system
    {
        SString s;
        s.raw = p;
        return s;
    }

    ~this() @trusted
    {
        if (raw !is null)
        {
            cwist_sstring_destroy(raw);
            raw = null;
        }
    }

    cwist_sstring* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    /// Gives up ownership: the caller destroys the returned object.
    cwist_sstring* release() @safe pure nothrow @nogc
    {
        auto p = raw;
        raw = null;
        return p;
    }

    /// Contents, borrowed: valid until the next mutation or destruction.
    const(char)[] opSlice() @trusted
    {
        return raw is null || raw.data is null ? "" : raw.data[0 .. length];
    }

    string toString() @trusted
    {
        return this[].idup;
    }

    size_t length() @trusted
    {
        return cwist_sstring_get_size(raw);
    }

    /// Replaces the contents with a copy of `text` (may contain NUL bytes).
    void assign(scope const(char)[] text) @trusted
    {
        .check(cwist_sstring_assign_len(raw, text.ptr, text.length), "cwist_sstring_assign_len");
    }

    /// Appends a copy of `text` (may contain NUL bytes).
    void append(scope const(char)[] text) @trusted
    {
        .check(cwist_sstring_append_len(raw, text.ptr, text.length), "cwist_sstring_append_len");
    }

    /// Appends `text` with `& < > " '` HTML-escaped.
    void appendEscaped(scope const(char)[] text) @trusted
    {
        .check(cwist_sstring_append_escaped(raw, cz(text)), "cwist_sstring_append_escaped");
    }

    void append(ref SString other) @trusted
    {
        .check(cwist_sstring_append_sstring(raw, other.raw), "cwist_sstring_append_sstring");
    }

    void appendEscaped(ref SString other) @trusted
    {
        .check(cwist_sstring_append_sstring_escaped(raw, other.raw),
                "cwist_sstring_append_sstring_escaped");
    }

    /// Replaces the contents with a copy of `other`.
    void copyFrom(ref SString other) @trusted
    {
        .check(cwist_sstring_copy_sstring(raw, other.raw), "cwist_sstring_copy_sstring");
    }

    /// Copies the contents into a fresh GC array (preserves embedded NUL bytes).
    char[] dup() @trusted
    {
        if (raw is null || raw.data is null)
            return null;
        return this[].dup;
    }

    /// The contents from byte `location` on, copied; throws when out of range.
    char[] tail(size_t location) @trusted
    {
        auto src = this[];
        if (location >= src.length)
            throw new CwistException("location out of range");
        return src[location .. $].dup;
    }

    /// A new string holding up to `count` bytes from `start`; throws when out of range.
    SString substr(size_t start, size_t count) @trusted
    {
        if (start > int.max || count > int.max)
            throw new CwistException("range out of bounds");
        auto p = cwist_sstring_substr(raw, cast(int) start, cast(int) count);
        if (p is null)
            throw new CwistException("cwist_sstring_substr failed");
        return adoptRaw(p);
    }

    void trim() @trusted
    {
        .check(cwist_sstring_trim(raw), "cwist_sstring_trim");
    }

    void trimLeft() @trusted
    {
        .check(cwist_sstring_ltrim(raw), "cwist_sstring_ltrim");
    }

    void trimRight() @trusted
    {
        .check(cwist_sstring_rtrim(raw), "cwist_sstring_rtrim");
    }

    /**
     * Resizes the buffer to `size` bytes. Shrinking below the current length
     * throws unless `truncate` is set.
     */
    void resize(size_t size, bool truncate = false) @trusted
    {
        .check(cwist_sstring_change_size(raw, size, truncate), "cwist_sstring_change_size");
    }

    /// strcmp-style comparison with `text`.
    int compare(scope const(char)[] text) @trusted
    {
        return cwist_sstring_compare(raw, cz(text));
    }

    int compare(ref SString other) @trusted
    {
        return cwist_sstring_compare_sstring(raw, other.raw);
    }

    /**
     * Points the string at `text` without copying. `text` must outlive this
     * string and be followed by a NUL byte (a string literal is). The first
     * mutation detaches into owned storage.
     */
    void borrow(string text) @system
    {
        .check(cwist_sstring_borrow(raw, text.ptr, text.length), "cwist_sstring_borrow");
    }

    /// Replaces the contents with `text`, moved into one CWIST-owned buffer.
    void adopt(scope const(char)[] text) @trusted
    {
        auto buf = cast(char[]) cwistAlloc(text.length + 1);
        if (text.length)
            buf[0 .. text.length] = text[];
        buf[text.length] = 0;
        if (!succeeded(cwist_sstring_adopt_len(raw, buf.ptr, text.length)))
        {
            cwist_free(buf.ptr);
            throw new CwistException("cwist_sstring_adopt_len failed");
        }
    }

    /**
     * Replaces the contents with the `[offset, offset + len)` window of a
     * copy of `block`; the whole copy is owned by the string.
     */
    void adoptRegion(scope const(char)[] block, size_t offset, size_t len) @trusted
    {
        if (offset > block.length || len > block.length - offset)
            throw new CwistException("region out of bounds");
        // One spare byte so base[offset + len] is always a valid NUL slot.
        auto buf = cast(char[]) cwistAlloc(block.length + 1);
        buf[0 .. block.length] = block[];
        buf[offset + len] = 0;
        if (!succeeded(cwist_sstring_adopt_region(raw, buf.ptr, offset, len)))
        {
            cwist_free(buf.ptr);
            throw new CwistException("cwist_sstring_adopt_region failed");
        }
    }
}

unittest
{
    auto s = SString.of("  hello ");
    assert(s.length == 8);
    s.trimLeft();
    assert(s[] == "hello ");
    s.trimRight();
    assert(s[] == "hello");
    s.append(", world");
    s.appendEscaped("<b>");
    assert(s.toString == "hello, world&lt;b&gt;", s.toString);
    assert(s.dup == "hello, world&lt;b&gt;");
    assert(s.tail(7) == "world&lt;b&gt;");
    auto sub = s.substr(7, 5);
    assert(sub[] == "world");
    assert(sub.compare("world") == 0 && sub.compare("zzz") < 0);
    auto other = SString.of(" x ");
    other.trim();
    assert(other[] == "x");
    assert(other.compare(sub) != 0);
    other.copyFrom(sub);
    assert(other.compare(sub) == 0);
    other.append(sub);
    assert(other[] == "worldworld");
    auto esc = SString.createEscaped();
    auto html = SString.of("<i>");
    esc.appendEscaped(html);
    assert(esc[] == "&lt;i&gt;", esc.toString);
    esc.resize(64);
    assert(esc[] == "&lt;i&gt;");
    import std.exception : assertThrown;

    assertThrown!CwistException(esc.resize(2));
    esc.resize(2, true);
    assert(esc[] == "&l");
    assertThrown!CwistException(sub.substr(99, 1));
    assertThrown!CwistException(sub.tail(99));
    assertThrown!CwistException(sub.compare("a\0b"));

    auto b = SString.create();
    b.borrow("literal");
    assert(b[] == "literal");
    b.append("!");
    assert(b[] == "literal!");
    b.adopt("moved");
    assert(b[] == "moved");
    b.adopt("a\0b\0c");
    assert(b.length == 5 && b[] == "a\0b\0c");
    assert(b.dup == "a\0b\0c");
    assert(b.tail(1) == "\0b\0c");
    assertThrown!CwistException(b.tail(b.length));
    b.adoptRegion("..window..", 2, 6);
    assert(b[] == "window", b.toString);
    b.append("s");
    assert(b[] == "windows");
    assertThrown!CwistException(b.adoptRegion("abc", 2, 5));
    b.assign("a\0b");
    assert(b.length == 3);
    auto rawPtr = b.release();
    assert(b.ptr is null);
    auto again = SString.adoptRaw(rawPtr);
    assert(again.length == 3);
}

unittest
{
    auto a = Arena.create();
    auto block = a.alloc(64);
    assert(block.length == 64);
    assert(a.owns(block.ptr));
    int local;
    assert(!a.owns(&local));
    auto big = Arena.create(64 * 1024);
    assert(big.alloc(32 * 1024) !is null);
    auto mem = cwistAlloc(16);
    assert(mem.length == 16 && (cast(ubyte[]) mem)[0] == 0);
    cwistFree(mem.ptr);
    import std.exception : assertThrown;

    assertThrown!CwistException(cz("a\0b"));
    assert(czOpt(null) is null);
}
