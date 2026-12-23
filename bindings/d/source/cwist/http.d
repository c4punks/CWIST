/**
 * HTTP messages: `Request` and `Response` views, owned requests and
 * responses, query maps, cookies, multipart bodies, Server-Sent Events,
 * streamed bodies and deferred (async) responses.
 *
 * Views (`Request`, `Response`, a borrowed `QueryMap`) are valid for the
 * handler call that received them. Slices they return point into C memory;
 * `.idup` what must outlive the call.
 */
module cwist.http;

import cwist.base;
import cwist.c;
import cwist.html : Component, Element, htmlBody, htmlOob, htmlView;

/// Standard reason phrase ("Not Found"), or null for an unknown status.
string statusReason(int status) @trusted
{
    auto p = cwist_http_status_reason(status);
    return p is null ? null : cast(string) cstr(p);
}

/// "GET", "POST", ... for a method.
string methodName(Method m) @trusted
{
    return cast(string) cstr(cwist_http_method_to_string(m));
}

/// Parses a method token; `Method.unknown` when it is not one.
Method parseMethod(scope const(char)[] text) @trusted
{
    return cast(Method) cwist_http_string_to_method_len(text.ptr, text.length);
}

/// Formats a Unix time as an HTTP-date (RFC 7231).
string formatHttpDate(long unixTime) @trusted
{
    char[64] buf = 0;
    cwist_http_format_date(cast(time_t) unixTime, buf.ptr, buf.length);
    return cstr(buf.ptr).idup;
}

/// Parses an HTTP-date into a Unix time.
long parseHttpDate(scope const(char)[] text) @trusted
{
    return cast(long) cwist_http_parse_date(cz(text));
}

/// Whether TCP_CORK coalescing is active for cleartext HTTP/1.1 responses.
bool tcpCorkEnabled() @trusted
{
    return cwist_tcp_cork_enabled();
}

/// Live reactor connections (accepted, not yet released).
long inflightConnections() @trusted
{
    return cwist_http_inflight_count();
}

/// Pipelined continuations dropped because the reactor post queue was full.
long continuationShedCount() @trusted
{
    return cwist_http_continuation_shed_count();
}

// --- Query maps ----------------------------------------------------------------

/**
 * A string-to-string map (`cwist_query_map`): query parameters, path
 * parameters, cookies, flash messages. Either owns its C map (`create`,
 * `parse`, `Request.cookies`) or borrows one from a request; not copyable.
 * Values returned by `get` and by iteration are borrowed until the entry is
 * changed or the map is destroyed. Not thread-safe.
 */
struct QueryMap
{
    package cwist_query_map* raw;
    package bool owned;

    @disable this(this);

    static QueryMap create() @trusted
    {
        QueryMap m;
        m.raw = cwist_query_map_create();
        if (m.raw is null)
            throw new CwistException("cwist_query_map_create failed");
        m.owned = true;
        return m;
    }

    /**
     * A map whose storage comes from `arena`. The arena must outlive the map.
     */
    static QueryMap createIn(ref Arena arena) @system
    {
        QueryMap m;
        m.raw = cwist_query_map_create_in_arena(arena.ptr);
        if (m.raw is null)
            throw new CwistException("cwist_query_map_create_in_arena failed");
        m.owned = true;
        return m;
    }

    /// Parses "a=1&b=2". Throws on an encoded NUL (%00) or allocation failure.
    static QueryMap parse(scope const(char)[] rawQuery) @safe
    {
        auto m = create();
        m.parseInto(rawQuery);
        return m;
    }

    package static QueryMap borrowed(cwist_query_map* p) @safe
    {
        QueryMap m;
        m.raw = p;
        return m;
    }

    ~this() @trusted
    {
        if (owned && raw !is null)
            cwist_query_map_destroy(raw);
        raw = null;
    }

    cwist_query_map* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    /// Adds the pairs of a raw query string; throws on an encoded NUL.
    void parseInto(scope const(char)[] rawQuery) @trusted
    {
        if (raw is null || cwist_query_map_parse_checked(raw, cz(rawQuery)) != 0)
            throw new CwistException("invalid query string");
    }

    /// Like `parseInto`, but skips what cannot be decoded instead of failing.
    void parseLenient(scope const(char)[] rawQuery) @trusted
    {
        if (raw !is null)
            cwist_query_map_parse(raw, cz(rawQuery));
    }

    /// Value for `key`, or null.
    const(char)[] get(scope const(char)[] key) @trusted
    {
        return raw is null ? null : cstr(cwist_query_map_get(raw, cz(key)));
    }

    /// All values stored for `key` in parse order (copied). Empty when absent.
    string[] getAll(scope const(char)[] key) @trusted
    {
        if (raw is null)
            return null;
        auto k = cz(key);
        const total = cwist_query_map_get_all(raw, k, null, 0);
        if (total == 0)
            return null;
        auto ptrs = new const(char)*[total];
        const got = cwist_query_map_get_all(raw, k, ptrs.ptr, ptrs.length);
        const count = got < ptrs.length ? got : ptrs.length;
        auto values = new string[count];
        foreach (i; 0 .. count)
            values[i] = cstr(ptrs[i]).idup;
        return values;
    }

    /// Sets `key` to a copy of `value`.
    void set(scope const(char)[] key, scope const(char)[] value) @trusted
    {
        if (raw is null)
            throw new CwistException("no map");
        cwist_query_map_set(raw, cz(key), cz(value));
    }

    void remove(scope const(char)[] key) @trusted
    {
        if (raw !is null)
            cwist_query_map_delete(raw, cz(key));
    }

    void clear() @trusted
    {
        if (raw !is null)
            cwist_query_map_clear(raw);
    }

    /// Number of entries.
    size_t length() @trusted
    {
        return raw is null ? 0 : raw.count;
    }

    /// `foreach (key, value; map)`. An exception from the body is rethrown after the C walk.
    int opApply(scope int delegate(const(char)[] key, const(char)[] value) dg) @trusted
    {
        static struct State
        {
            int delegate(const(char)[], const(char)[]) dg;
            int result;
            Throwable failure;
        }

        static extern (C) void visit(const(char)* key, const(char)* value, void* ctx) nothrow
        {
            auto st = cast(State*) ctx;
            if (st.result != 0 || st.failure !is null)
                return;
            try
                st.result = st.dg(cstr(key), cstr(value));
            catch (Throwable t)
                st.failure = t;
        }

        if (raw is null)
            return 0;
        State st = State(dg);
        cwist_query_map_foreach(raw, &visit, &st);
        if (st.failure !is null)
            throw st.failure;
        return st.result;
    }
}

// --- Cookies -------------------------------------------------------------------

/// Attributes of a Set-Cookie header.
struct CookieOptions
{
    string path;
    string domain;
    int maxAgeSeconds; /// > 0 emits Max-Age
    bool httpOnly;
    bool secure;
    string sameSite; /// "Strict", "Lax" or "None"

    package cwist_cookie_options toC() const @safe
    {
        auto o = zeroed!cwist_cookie_options;
        o.path = czOpt(path);
        o.domain = czOpt(domain);
        o.max_age_seconds = maxAgeSeconds;
        o.http_only = httpOnly;
        o.secure = secure;
        o.same_site = czOpt(sameSite);
        return o;
    }
}

/// Parses a Cookie header value ("a=1; b=2") into an owned map.
QueryMap parseCookies(scope const(char)[] header) @trusted
{
    auto m = QueryMap.create();
    cwist_cookie_parse(m.raw, cz(header));
    return m;
}

/// Cookie `name` from a map built by `parseCookies`, or null.
const(char)[] cookie(ref QueryMap cookies, scope const(char)[] name) @trusted
{
    return cookies.raw is null ? null : cstr(cwist_cookie_get(cookies.raw, cz(name)));
}

/// Percent-encodes a cookie value.
string encodeCookie(scope const(char)[] value) @trusted
{
    auto p = cwist_cookie_encode(cz(value));
    if (p is null)
        throw new CwistException("cwist_cookie_encode failed");
    return takeCString(p);
}

/// Decodes a percent-encoded cookie value. Throws on an encoded NUL.
string decodeCookie(scope const(char)[] encoded) @trusted
{
    auto buf = new char[encoded.length + 1];
    const n = cwist_cookie_decode(cz(encoded), buf.ptr, buf.length);
    if (n < 0)
        throw new CwistException("invalid cookie encoding");
    return cast(string) buf[0 .. n];
}

// --- Multipart -----------------------------------------------------------------

/// One part of a multipart/form-data body; slices are borrowed from the `Multipart`.
struct MultipartField
{
    const(char)[] name;
    const(char)[] filename; /// null for a non-file field
    const(char)[] contentType; /// null when the part has none
    const(ubyte)[] data;
}

/**
 * A parsed multipart/form-data body. Owns the C result; not copyable. The
 * fields it yields are valid until it is destroyed.
 */
struct Multipart
{
    private cwist_multipart_result* raw;

    @disable this(this);

    /// Parses `body_` with `boundary` (no leading hyphens). Throws when malformed.
    static Multipart parse(scope const(void)[] body_, scope const(char)[] boundary) @trusted
    {
        Multipart m;
        m.raw = cwist_multipart_parse(cast(const(char)*) body_.ptr, body_.length, cz(boundary));
        if (m.raw is null)
            throw new CwistException("malformed multipart body");
        return m;
    }

    /// The boundary parameter of a Content-Type header value, or null.
    static string boundaryOf(scope const(char)[] contentType) @trusted
    {
        return takeCString(cwist_multipart_extract_boundary(cz(contentType)));
    }

    ~this() @trusted
    {
        if (raw !is null)
        {
            cwist_multipart_result_destroy(raw);
            raw = null;
        }
    }

    cwist_multipart_result* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    /// `foreach (field; multipart)`.
    int opApply(scope int delegate(MultipartField) dg) @trusted
    {
        if (raw is null)
            return 0;
        for (auto f = raw.fields; f !is null; f = f.next)
        {
            auto field = MultipartField(cstr(f.name), cstr(f.filename), cstr(f.content_type),
                    f.data is null ? null : (cast(const(ubyte)*) f.data)[0 .. f.data_len]);
            if (auto r = dg(field))
                return r;
        }
        return 0;
    }

    /// First field named `name`; `found` reports whether there is one.
    MultipartField field(scope const(char)[] name, out bool found) @trusted
    {
        foreach (f; this)
            if (f.name == name)
            {
                found = true;
                return f;
            }
        return MultipartField.init;
    }
}

// --- Request ---------------------------------------------------------------------

/**
 * Borrowed view of a request, valid for the handler call only. Slices
 * returned by its methods point into C memory: copy (`.idup`) what must
 * outlive the call.
 */
struct Request
{
    package cwist_http_request* raw;

    /// The underlying C request, for calling the raw API.
    cwist_http_request* ptr() @safe pure
    {
        return raw;
    }

    Method method() @trusted
    {
        return cast(Method) cwist_http_request_method(raw);
    }

    /// Path without the query string.
    const(char)[] path() @trusted
    {
        size_t n;
        auto p = cwist_http_request_path(raw, &n);
        return view(p, n);
    }

    /// Raw query string without '?'; null when there is none.
    const(char)[] query() @trusted
    {
        size_t n;
        auto p = cwist_http_request_query(raw, &n);
        return view(p, n);
    }

    const(char)[] httpVersion() @trusted
    {
        size_t n;
        auto p = cwist_http_request_version(raw, &n);
        return view(p, n);
    }

    /// Body bytes (may contain NUL bytes).
    const(ubyte)[] body() @trusted
    {
        size_t n;
        auto p = cwist_http_request_body(raw, &n);
        return p is null ? null : (cast(const(ubyte)*) p)[0 .. n];
    }

    /// First header named `name` (case-insensitive), or null.
    const(char)[] header(scope const(char)[] name) @trusted
    {
        return cstr(cwist_http_request_header(raw, cz(name)));
    }

    /// Decoded query parameter, or null.
    const(char)[] queryParam(scope const(char)[] name) @trusted
    {
        return cstr(cwist_http_request_query_param(raw, cz(name)));
    }

    /// All decoded values for query parameter `name` in parse order.
    string[] queryParamAll(scope const(char)[] name) @safe
    {
        return queryParams().getAll(name);
    }

    /// `:param` path segment of the matched route, or null.
    const(char)[] pathParam(scope const(char)[] name) @trusted
    {
        return cstr(cwist_http_request_path_param(raw, cz(name)));
    }

    /// All decoded query parameters (borrowed from the request).
    QueryMap queryParams() @trusted
    {
        return QueryMap.borrowed(raw is null ? null : raw.query_params);
    }

    /// All path parameters of the matched route (borrowed from the request).
    QueryMap pathParams() @trusted
    {
        return QueryMap.borrowed(raw is null ? null : raw.path_params);
    }

    /// The Cookie header parsed into an owned map (empty without the header).
    QueryMap cookies() @safe
    {
        return parseCookies(header("Cookie"));
    }

    /// One cookie value, copied; null when absent.
    string cookie(scope const(char)[] name) @safe
    {
        auto jar = cookies();
        auto v = .cookie(jar, name);
        return v is null ? null : v.idup;
    }

    /**
     * The body parsed as multipart/form-data, using the boundary of the
     * Content-Type header. Throws when the request is not multipart or the
     * body is malformed. The result copies what it needs from the body.
     */
    Multipart multipart() @safe
    {
        auto boundary = Multipart.boundaryOf(header("Content-Type"));
        if (boundary is null)
            throw new CwistException("request is not multipart/form-data");
        return Multipart.parse(body, boundary);
    }

    /// Peer address as text (IPv4-mapped IPv6 is shown as IPv4); null when unknown.
    string clientIp() @trusted
    {
        return takeSString(cwist_http_request_client_ip(raw));
    }

    /// Whether the client asked for an HTML fragment (htmx, Turbo frames).
    bool wantsFragment() @trusted
    {
        return cwist_http_request_wants_fragment(raw);
    }

    /// Element id the fragment is swapped into, or null.
    const(char)[] fragmentTarget() @trusted
    {
        return cstr(cwist_http_request_fragment_target(raw));
    }

    /// Iterates the headers in order: `foreach (name, value; req.headers)`.
    auto headers() @safe
    {
        static struct Headers
        {
            cwist_http_request* raw;

            int opApply(scope int delegate(const(char)[], const(char)[]) dg) @trusted
            {
                static struct State
                {
                    int delegate(const(char)[], const(char)[]) dg;
                    int result;
                    Throwable failure;
                }

                static extern (C) int visit(void* ctx, const(char)* name, size_t nlen,
                        const(char)* value, size_t vlen) nothrow
                {
                    auto st = cast(State*) ctx;
                    try
                        st.result = st.dg(name[0 .. nlen], value[0 .. vlen]);
                    catch (Throwable t)
                    {
                        st.failure = t;
                        return 1;
                    }
                    return st.result;
                }

                State st = State(dg, 0);
                cwist_http_request_foreach_header(raw, &visit, &st);
                if (st.failure !is null)
                    throw st.failure;
                return st.result;
            }
        }

        return Headers(raw);
    }

    /**
     * Defers the response: the handler returns without answering and the
     * returned handle completes the exchange later, from any thread. After
     * this call the handler must not touch this request or `res` again.
     * Throws when the exchange cannot be deferred (including during in-memory
     * dispatch such as `App.dispatch`, `App.dispatchStream`, `TestClient`,
     * and `Router.serve`).
     */
    Async defer(Response res) @trusted
    {
        if (inMemoryDispatch)
            throw new CwistException("cannot defer an in-memory dispatch");
        auto a = cwist_async_defer(raw, res.live());
        if (a is null)
            throw new CwistException("cwist_async_defer failed");
        // The first reference is dropped by completion; this one keeps the
        // handle valid for late calls through the Async object.
        return new Async(cwist_async_retain(a));
    }

    /**
     * Turns the connection into a live Server-Sent Events stream (cleartext
     * HTTP/1.x only). The SSE head is written at once; the stream owns the
     * socket and may outlive the handler. Throws on HTTPS, HTTP/2 and HTTP/3.
     */
    SseStream sseOpen() @trusted
    {
        auto s = cwist_sse_stream_open(raw);
        if (s is null)
            throw new CwistException("cwist_sse_stream_open failed");
        return new SseStream(s);
    }
}

/**
 * A request owned by D code (parsed from bytes or created empty). Not
 * copyable; destroyed with the struct. Use it like a `Request`.
 */
struct OwnedRequest
{
    Request view;
    alias view this;

    @disable this(this);

    /// Parses a complete HTTP/1.x request; the body may be binary. Throws when malformed.
    static OwnedRequest parse(scope const(void)[] rawRequest) @trusted
    {
        OwnedRequest r;
        r.view.raw = cwist_http_parse_request_len(cast(const(char)*) rawRequest.ptr, rawRequest.length);
        if (r.view.raw is null)
            throw new CwistException("malformed HTTP request");
        return r;
    }

    /// An empty request, to fill through the raw API.
    static OwnedRequest create() @trusted
    {
        OwnedRequest r;
        r.view.raw = cwist_http_request_create();
        if (r.view.raw is null)
            throw new CwistException("cwist_http_request_create failed");
        return r;
    }

    ~this() @trusted
    {
        if (view.raw !is null)
        {
            cwist_http_request_destroy(view.raw);
            view.raw = null;
        }
    }
}

// --- Response --------------------------------------------------------------------

/// A Server-Sent Event. Empty `event`/`id` are omitted; `retryMs` -1 omits retry.
struct SseEvent
{
    string data;
    string event;
    string id;
    int retryMs = -1;

    package cwist_sse_event_t toC() const @safe
    {
        auto e = zeroed!cwist_sse_event_t;
        e.event = event.length ? cz(event) : null;
        e.id = id.length ? cz(id) : null;
        e.retry_ms = retryMs;
        e.data = cz(data);
        return e;
    }
}

// Thread-local flag set while an in-memory dispatcher runs handlers on this
// thread. Those paths destroy req/res on return without calling
// cwist_async_dispatch_ack(), so Request.defer must reject them.
private bool inMemoryDispatch;

package struct InMemoryDispatch
{
    private bool outer;

    @disable this(this);

    static InMemoryDispatch enter() @trusted nothrow @nogc
    {
        const prev = inMemoryDispatch;
        inMemoryDispatch = true;
        return InMemoryDispatch(prev);
    }

    ~this() @trusted nothrow @nogc
    {
        inMemoryDispatch = outer;
    }
}

private extern (C) void releasePinnedBody(const(void)* ptr, size_t len, void* ctx) nothrow
{
    unrootBox(ctx);
}

/// Borrowed view of a response, valid for the handler call only.
struct Response
{
    package cwist_http_response* raw;

    cwist_http_response* ptr() @safe pure
    {
        return raw;
    }

    /// True once `Request.defer` has handed this response to an `Async` handle.
    bool isDeferred() const @trusted pure nothrow @nogc
    {
        return raw !is null && raw.deferred;
    }

    package cwist_http_response* live() @trusted
    {
        if (raw is null)
            throw new CwistException("response is null");
        if (raw.deferred)
            throw new CwistException("response has been deferred");
        return raw;
    }

    int status() @trusted
    {
        if (raw is null || raw.deferred)
            return 0;
        return cast(int) cwist_http_response_status(raw);
    }

    void status(int code) @trusted
    {
        cwist_http_response_set_status(live(), cast(cwist_http_status_t) code);
    }

    /// Copies `data` into the body.
    void body(scope const(void)[] data) @trusted
    {
        if (cwist_http_response_set_body(live(), data.ptr, data.length) != 0)
            throw new CwistException("cwist_http_response_set_body failed");
    }

    /// Current body bytes.
    const(ubyte)[] body() @trusted
    {
        if (raw is null || raw.deferred)
            return null;
        size_t n;
        auto p = cwist_http_response_body(raw, &n);
        return p is null ? null : (cast(const(ubyte)*) p)[0 .. n];
    }

    /**
     * Zero-copy body: the response sends `data` without copying it. `data`
     * is kept alive (pinned as a GC root) until CWIST has sent or dropped
     * the body.
     */
    void bodyPinned(immutable(void)[] data) @trusted
    {
        auto r = live();
        if (data.ptr is null && data.length > 0)
            return;
        // C skips ptr_body_cleanup when ptr_body is NULL, so do not root
        // anything for null/empty slices.
        if (data.length == 0 || data.ptr is null)
        {
            cwist_http_response_set_body_ptr(r, null, 0);
            return;
        }
        cwist_http_response_set_body_ptr_managed(r, data.ptr, data.length, &releasePinnedBody,
                rootBox(data));
    }

    /**
     * Zero-copy body without lifetime management: `data` must stay valid
     * and unchanged until the response has been sent.
     */
    void bodyBorrowed(const(void)[] data) @system
    {
        cwist_http_response_set_body_ptr(live(), data.ptr, data.length);
    }

    /// Adds a header (the name and value are copied).
    void header(scope const(char)[] name, scope const(char)[] value) @trusted
    {
        check(cwist_http_response_header_add(live(), cz(name), cz(value)),
                "cannot add header " ~ name.idup);
    }

    /// First header named `name`, or null.
    const(char)[] header(scope const(char)[] name) @trusted
    {
        if (raw is null || raw.deferred)
            return null;
        return cstr(cwist_http_response_header(raw, cz(name)));
    }

    /// Removes every header named `name`; returns how many were removed.
    size_t removeHeader(scope const(char)[] name) @trusted
    {
        return cwist_http_header_remove(&live().headers, cz(name));
    }

    /// Sets status, Content-Type and body in one call.
    void send(int code, scope const(char)[] contentType, scope const(void)[] data) @safe
    {
        status = code;
        if (contentType.length)
            header("Content-Type", contentType);
        body = data;
    }

    /**
     * Streams a file as the body (sendfile where available). Returns the
     * file size. `contentTypeHint` null derives the type from the extension.
     */
    size_t sendFile(scope const(char)[] filePath, scope const(char)[] contentTypeHint = null) @trusted
    {
        size_t size;
        check(cwist_http_response_send_file(live(), cz(filePath), czOpt(contentTypeHint), &size),
                "cannot send file " ~ filePath.idup);
        return size;
    }

    /// Sets the Alt-Svc value advertised with this response.
    void altSvc(scope const(char)[] value) @trusted
    {
        cwist_http_response_set_alt_svc(live(), cz(value));
    }

    /// Adds the default security headers (CSP, X-Frame-Options, ...) that are missing.
    void addSecurityHeaders() @trusted
    {
        cwist_http_response_add_security_headers(live());
    }

    /// Adds Strict-Transport-Security; call on TLS responses only.
    void addHsts() @trusted
    {
        cwist_http_response_add_hsts(live());
    }

    /// Adds a Set-Cookie header; the value is percent-encoded.
    void setCookie(scope const(char)[] name, scope const(char)[] value,
            CookieOptions opts = CookieOptions.init) @trusted
    {
        auto o = opts.toC();
        if (cwist_cookie_set(live(), cz(name), cz(value), &o) != 0)
            throw new CwistException("cwist_cookie_set failed");
    }

    /**
     * Adds a Set-Cookie header with optional RFC 6265 `Expires` (HTTP-date)
     * and CHIPS `Partitioned` attributes. `partitioned` requires `opts.secure`.
     */
    void setCookieEx(scope const(char)[] name, scope const(char)[] value,
            CookieOptions opts = CookieOptions.init,
            scope const(char)[] expiresHttpDate = null, bool partitioned = false) @trusted
    {
        auto o = opts.toC();
        check(cwist_cookie_set_ex(live(), cz(name), cz(value), &o, czOpt(expiresHttpDate), partitioned),
                "cwist_cookie_set_ex failed");
    }

    /// Adds a Set-Cookie header that deletes cookie `name` (default path).
    void deleteCookie(scope const(char)[] name) @trusted
    {
        if (cwist_cookie_delete(live(), cz(name)) != 0)
            throw new CwistException("cwist_cookie_delete failed");
    }

    /// Deletes a cookie that was set with the path/domain/security in `opts`.
    void deleteCookie(scope const(char)[] name, CookieOptions opts) @trusted
    {
        auto o = opts.toC();
        if (cwist_cookie_delete_ex(live(), cz(name), &o) != 0)
            throw new CwistException("cwist_cookie_delete_ex failed");
    }

    // --- streamed (chunked) body ---

    /**
     * Switches to a chunked body produced by `streamWrite`. A body set
     * before is discarded.
     */
    void streamBegin() @trusted
    {
        if (cwist_http_response_stream_begin(live()) != 0)
            throw new CwistException("cwist_http_response_stream_begin failed");
    }

    /// Writes one chunk. Throws when the stream is not open or the client is gone.
    void streamWrite(scope const(void)[] chunk) @trusted
    {
        if (cwist_http_response_stream_write(live(), cast(const(char)*) chunk.ptr, chunk.length) != 0)
            throw new CwistException("cwist_http_response_stream_write failed");
    }

    /// Ends the chunked body. Returning from the handler ends it too.
    void streamEnd() @trusted
    {
        if (cwist_http_response_stream_end(live()) != 0)
            throw new CwistException("cwist_http_response_stream_end failed");
    }

    // --- Server-Sent Events, response mode ---

    /// Adds the SSE headers; the events appended afterwards go out when the handler returns.
    void sseInit() @trusted
    {
        check(cwist_sse_response_init(live()), "cwist_sse_response_init");
    }

    /// Appends one event to the body.
    void sseEvent(SseEvent ev) @trusted
    {
        auto e = ev.toC();
        check(cwist_sse_response_write(live(), &e), "cwist_sse_response_write");
    }

    /// Appends one event given field by field; null `event`/`id` are omitted.
    void sseEvent(scope const(char)[] event, scope const(char)[] id, int retryMs,
            scope const(char)[] data) @trusted
    {
        check(cwist_sse_response_event(live(), czOpt(event), czOpt(id), retryMs, cz(data)),
                "cwist_sse_response_event");
    }

    /// Appends an SSE comment line (keep-alive).
    void sseComment(scope const(char)[] text) @trusted
    {
        check(cwist_sse_response_comment(live(), cz(text)), "cwist_sse_response_comment");
    }

    // --- HTML over the wire (raw element trees, then `cwist.html` values) ---

    /**
     * Renders an element tree as the HTML body. `root` is consumed
     * (destroyed) in every case. `document` adds the doctype.
     */
    void setHtml(cwist_html_element_t* root, bool document) @system
    {
        if (raw is null || raw.deferred)
        {
            if (root !is null)
                cwist_html_element_destroy(root);
            live();
        }
        if (cwist_http_response_set_html(raw, root, document) != 0)
            throw new CwistException("cwist_http_response_set_html failed");
    }

    /**
     * Answers with `content` alone for a fragment request and with a full
     * document otherwise, wrapped by `layout` when given. `content` is
     * consumed; `layout` is not.
     */
    void setView(Request req, cwist_html_element_t* content, cwist_html_component_t* layout = null,
            const(void)* layoutProps = null) @system
    {
        if (raw is null || raw.deferred)
        {
            if (content !is null)
                cwist_html_element_destroy(content);
            live();
        }
        if (cwist_http_response_set_view(req.raw, raw, content, layout, layoutProps) != 0)
            throw new CwistException("cwist_http_response_set_view failed");
    }

    /**
     * Appends an out-of-band element (it must have an id) to a fragment
     * response; dropped for full-page requests. `el` is consumed.
     */
    void addOob(Request req, cwist_html_element_t* el) @system
    {
        if (raw is null || raw.deferred)
        {
            if (el !is null)
                cwist_html_element_destroy(el);
            live();
        }
        if (cwist_http_response_add_oob(req.raw, raw, el) != 0)
            throw new CwistException("cwist_http_response_add_oob failed");
    }

    /// `setHtml` for an `Element`, which is consumed.
    void setHtml(Element root, bool document = true) @safe
    {
        htmlBody(this, root, document);
    }

    /// `setView` for an `Element`, which is consumed.
    void setView(Request req, Element content) @safe
    {
        htmlView(this, req, content);
    }

    /**
     * `setView` with the full document wrapped by a D `Component`: its
     * render delegate gets `layoutProps` and `content` as the only child.
     * A layout that fails to render makes this throw.
     */
    void setView(Request req, Element content, ref Component layout, const(void)* layoutProps = null) @safe
    {
        htmlView(this, req, content, layout, layoutProps);
    }

    /// `addOob` for an `Element`, which is consumed.
    void addOob(Request req, Element el) @safe
    {
        htmlOob(this, req, el);
    }

    /// Redirects so that both plain navigation and htmx requests follow (303 or HX-Redirect).
    void htmlRedirect(Request req, scope const(char)[] location) @trusted
    {
        if (cwist_http_response_html_redirect(req.raw, live(), cz(location)) != 0)
            throw new CwistException("cwist_http_response_html_redirect failed");
    }

    // --- serialization ---

    /// The complete HTTP/1.x response (status line, headers, body) as bytes.
    immutable(ubyte)[] serialize() @trusted
    {
        char* buf;
        size_t len;
        if (cwist_http_response_serialize(live(), &buf, &len) != 0)
            throw new CwistException("cwist_http_response_serialize failed");
        scope (exit)
            cwist_free(buf);
        return (cast(ubyte*) buf)[0 .. len].idup;
    }

    /// Text form of the whole response, for logging and debugging.
    string stringify() @trusted
    {
        auto s = cwist_http_stringify_response(live());
        if (s is null)
            throw new CwistException("cwist_http_stringify_response failed");
        return takeSString(s);
    }
}

/**
 * A response owned by D code. Not copyable; destroyed with the struct unless
 * ownership moved to CWIST (`Async.respondWith`). Use it like a `Response`.
 */
struct OwnedResponse
{
    Response view;
    alias view this;

    @disable this(this);

    static OwnedResponse create() @trusted
    {
        OwnedResponse r;
        r.view.raw = cwist_http_response_create();
        if (r.view.raw is null)
            throw new CwistException("cwist_http_response_create failed");
        return r;
    }

    /// A response allocated from `arena`, which must outlive it.
    static OwnedResponse createIn(ref Arena arena) @system
    {
        OwnedResponse r;
        r.view.raw = cwist_http_response_create_in_arena(arena.ptr);
        if (r.view.raw is null)
            throw new CwistException("cwist_http_response_create_in_arena failed");
        return r;
    }

    ~this() @trusted
    {
        if (view.raw !is null)
        {
            cwist_http_response_destroy(view.raw);
            view.raw = null;
        }
    }

    /// Gives up ownership: the caller (or CWIST) destroys the returned response.
    cwist_http_response* release() @safe pure nothrow @nogc
    {
        auto p = view.raw;
        view.raw = null;
        return p;
    }
}

/// Continues a middleware chain.
struct Next
{
    package cwist_handler_func fn;
    package cwist_http_request* req;
    package cwist_http_response* res;

    void opCall() @trusted
    {
        if (fn !is null)
            fn(req, res);
    }
}

// --- Deferred responses ----------------------------------------------------------

/**
 * Handle of a deferred response (`Request.defer`). Complete the exchange
 * exactly once with `respond`, `respondWith` or `abort`; the first completion
 * wins and every later call returns false without touching C. All methods
 * are thread-safe. The object holds its own reference to the C handle, so a
 * late or repeated call never reads freed memory; the reference is dropped by
 * the first completion call, by `forget`, or by the GC finalizer.
 */
final class Async
{
    private cwist_async* raw;
    private shared(uint) lock;

    package this(cwist_async* a) @trusted
    {
        raw = a;
    }

    ~this() @trusted
    {
        auto a = take();
        if (a !is null)
            cwist_async_release(a);
    }

    private void lockState() @trusted nothrow @nogc
    {
        import core.atomic : cas;

        while (!cas(&lock, 0u, 1u))
        {
        }
    }

    private void unlockState() @trusted nothrow @nogc
    {
        import core.atomic : atomicStore, MemoryOrder;

        atomicStore!(MemoryOrder.rel)(lock, 0u);
    }

    private cwist_async* take() @trusted nothrow @nogc
    {
        lockState();
        scope (exit)
            unlockState();
        auto a = raw;
        raw = null;
        return a;
    }

    private cwist_async* retain() @trusted
    {
        lockState();
        scope (exit)
            unlockState();
        if (raw is null)
            return null;
        return cwist_async_retain(raw);
    }

    /// True until a completion call went through this object.
    bool pending() @trusted
    {
        lockState();
        scope (exit)
            unlockState();
        return raw !is null;
    }

    /**
     * Answers 504 if the exchange is still pending after `ms` milliseconds.
     * No effect once completed through this object.
     */
    void timeout(ulong ms) @trusted
    {
        auto a = retain();
        if (a is null)
            return;
        scope (exit)
            cwist_async_release(a);
        cwist_async_set_timeout(a, ms);
    }

    /**
     * Blocks until dispatch has handed the exchange over. A producer thread
     * calls this before it touches the deferred request or response
     * directly; the completion calls wait on their own.
     */
    void waitDispatched() @trusted
    {
        auto a = retain();
        if (a is null)
            return;
        scope (exit)
            cwist_async_release(a);
        cwist_async_wait_dispatched(a);
    }

    /// Completes with a status, content type (may be null) and a copied body.
    bool respond(int status, scope const(char)[] contentType, scope const(void)[] body_) @trusted
    {
        auto ct = czOpt(contentType);
        auto a = take();
        if (a is null)
            return false;
        scope (exit)
            cwist_async_release(a);
        return cwist_async_respond(a, cast(cwist_http_status_t) status, ct, body_.ptr, body_.length);
    }

    /**
     * Completes with a response built by the caller. On true CWIST owns the
     * response (`res` is emptied); on false `res` keeps it. Build `res` on
     * the thread that calls this.
     */
    bool respondWith(ref OwnedResponse res) @trusted
    {
        if (res.view.raw is null)
            return false;
        auto a = take();
        if (a is null)
            return false;
        scope (exit)
            cwist_async_release(a);
        if (!cwist_async_respond_with(a, res.view.raw))
            return false;
        res.release();
        return true;
    }

    /// Completes with an error status and closes the connection.
    bool abort(int status) @trusted
    {
        auto a = take();
        if (a is null)
            return false;
        scope (exit)
            cwist_async_release(a);
        return cwist_async_abort(a, cast(cwist_http_status_t) status);
    }

    /**
     * Drops this object's reference without completing. Use it when another
     * owner (a timeout set with `timeout`) will finish the exchange.
     */
    void forget() @trusted
    {
        auto a = take();
        if (a !is null)
            cwist_async_release(a);
    }
}

// --- Server-Sent Events, stream mode ----------------------------------------------

/**
 * A live SSE connection (`Request.sseOpen`). Owns the socket: `close` (or the
 * GC finalizer) closes it. Sends are serialized by CWIST, so several threads
 * may send; `close` must not race with a send on another thread. Calls after
 * `close` throw.
 */
final class SseStream
{
    private cwist_sse_stream_t* raw;

    package this(cwist_sse_stream_t* s) @safe
    {
        raw = s;
    }

    ~this() @trusted
    {
        close();
    }

    private cwist_sse_stream_t* live() @safe
    {
        if (raw is null)
            throw new CwistException("SSE stream is closed");
        return raw;
    }

    bool isOpen() const @safe pure nothrow @nogc
    {
        return raw !is null;
    }

    /// Sends one event now. Throws when the client is gone.
    void send(SseEvent ev) @trusted
    {
        auto e = ev.toC();
        check(cwist_sse_stream_write(live(), &e), "cwist_sse_stream_write");
    }

    /// Sends one event given field by field; null `event`/`id` are omitted.
    void send(scope const(char)[] event, scope const(char)[] id, int retryMs, scope const(char)[] data) @trusted
    {
        check(cwist_sse_stream_send(live(), czOpt(event), czOpt(id), retryMs, cz(data)),
                "cwist_sse_stream_send");
    }

    /// Sends a comment line (keep-alive).
    void comment(scope const(char)[] text) @trusted
    {
        check(cwist_sse_stream_comment(live(), cz(text)), "cwist_sse_stream_comment");
    }

    /// Closes the stream and its socket. Idempotent.
    void close() @trusted nothrow
    {
        auto s = raw;
        raw = null;
        if (s !is null)
        {
            try
                cwist_sse_stream_close(s);
            catch (Throwable)
            {
            }
        }
    }
}

// --- Tests -------------------------------------------------------------------------

unittest
{
    assert(statusReason(404) == "Not Found");
    assert(statusReason(799) is null);
    assert(methodName(Method.patch) == "PATCH");
    assert(parseMethod("DELETE") == Method.delete_);
    assert(parseMethod("NOPE") == Method.unknown);
    auto date = formatHttpDate(784_111_777);
    assert(date == "Sun, 06 Nov 1994 08:49:37 GMT", date);
    assert(parseHttpDate(date) == 784_111_777);
    tcpCorkEnabled();
    assert(inflightConnections() >= 0);
    assert(continuationShedCount() >= 0);
}

unittest
{
    import std.exception : assertThrown;

    auto m = QueryMap.parse("a=1&b=two%20words");
    assert(m.get("a") == "1" && m.get("b") == "two words");
    assert(m.get("zz") is null);
    m.set("c", "3");
    assert(m.length == 3);
    string[string] seen;
    foreach (k, v; m)
        seen[k.idup] = v.idup;
    assert(seen == ["a": "1", "b": "two words", "c": "3"]);
    m.remove("a");
    assert(m.get("a") is null && m.length == 2);
    // An exception from the loop body comes back after the C walk.
    assertThrown!Exception(() {
        foreach (k, v; m)
            throw new Exception("stop");
    }());
    int rounds;
    foreach (k, v; m)
    {
        rounds++;
        break;
    }
    assert(rounds == 1);
    m.clear();
    assert(m.length == 0);
    assertThrown!CwistException(m.parseInto("x=%00"));
    m.parseLenient("p=q");
    assert(m.get("p") == "q");
    assertThrown!CwistException(m.get("a\0b"));

    auto arena = Arena.create();
    auto inArena = QueryMap.createIn(arena);
    inArena.set("k", "v");
    assert(inArena.get("k") == "v");
    destroy(inArena);

    QueryMap none;
    assert(none.get("a") is null && none.getAll("a").length == 0 && none.length == 0);
    foreach (k, v; none)
        assert(0);

    auto multi = QueryMap.parse("tag=a&tag=b&other=1");
    assert(multi.getAll("tag") == ["a", "b"]);
    assert(multi.getAll("missing").length == 0);
}

unittest
{
    auto jar = parseCookies("sid=abc%20def; theme=dark");
    assert(cookie(jar, "sid") == "abc def");
    assert(cookie(jar, "theme") == "dark");
    assert(cookie(jar, "none") is null);
    assert(encodeCookie("a b;c") == "a%20b%3Bc", encodeCookie("a b;c"));
    assert(decodeCookie("a%20b%3Bc") == "a b;c");
    import std.exception : assertThrown;

    assertThrown!CwistException(decodeCookie("bad%00"));
}

unittest
{
    import std.exception : assertThrown;

    enum body_ = "--XX\r\nContent-Disposition: form-data; name=\"title\"\r\n\r\nhello\r\n"
        ~ "--XX\r\nContent-Disposition: form-data; name=\"file\"; filename=\"a.bin\"\r\n"
        ~ "Content-Type: application/octet-stream\r\n\r\n\x00\x01\x02\r\n--XX--\r\n";
    assert(Multipart.boundaryOf("multipart/form-data; boundary=XX") == "XX");
    assert(Multipart.boundaryOf("text/plain") is null);
    auto mp = Multipart.parse(body_, "XX");
    size_t n;
    foreach (f; mp)
        n++;
    assert(n == 2);
    bool found;
    auto title = mp.field("title", found);
    assert(found && title.data == cast(const(ubyte)[]) "hello" && title.filename is null);
    auto file = mp.field("file", found);
    assert(found && file.filename == "a.bin" && file.contentType == "application/octet-stream");
    assert(file.data == [0, 1, 2]);
    mp.field("absent", found);
    assert(!found);
    assertThrown!CwistException(Multipart.parse("garbage", "XX"));

    auto req = OwnedRequest.parse("POST /up?x=1&y=2 HTTP/1.1\r\nHost: h\r\nCookie: sid=s1\r\n"
            ~ "Content-Type: multipart/form-data; boundary=XX\r\nContent-Length: "
            ~ imported!"std.conv".to!string(body_.length) ~ "\r\n\r\n" ~ body_);
    assert(req.method == Method.post && req.path == "/up");
    assert(req.cookie("sid") == "s1" && req.cookie("nope") is null);
    auto qp = req.queryParams;
    assert(qp.length == 2 && qp.get("y") == "2");
    assert(req.pathParams.length == 0);
    auto parts = req.multipart();
    parts.field("file", found);
    assert(found);
    assert(!req.wantsFragment && req.fragmentTarget is null);
    assert(req.clientIp is null);
    assertThrown!CwistException(OwnedRequest.parse("not http"));
    // A throwing loop body does not unwind through the C header walk.
    assertThrown!Exception(() {
        foreach (name, value; req.headers)
            throw new Exception("stop");
    }());

    auto plain = OwnedRequest.parse("GET / HTTP/1.1\r\nHost: h\r\nHX-Request: true\r\nHX-Target: box\r\n\r\n");
    assertThrown!CwistException(plain.multipart());
    assert(plain.wantsFragment && plain.fragmentTarget == "box");
    auto empty = OwnedRequest.create();
    assert(empty.ptr !is null && empty.method == Method.get);
}

unittest
{
    import std.algorithm : canFind, startsWith;
    import std.exception : assertThrown;

    auto res = OwnedResponse.create();
    res.send(201, "text/plain", "made");
    res.header("X-A", "1");
    res.header("X-A", "2");
    assert(res.removeHeader("x-a") == 2 && res.header("X-A") is null);
    res.setCookie("sid", "a b", CookieOptions("/", null, 60, true, true, "Lax"));
    auto setCookie = res.header("Set-Cookie");
    assert(setCookie.canFind("sid=a%20b") && setCookie.canFind("Max-Age=60")
            && setCookie.canFind("HttpOnly") && setCookie.canFind("SameSite=Lax"), setCookie);
    auto resEx = OwnedResponse.create();
    resEx.setCookieEx("part", "v 1", CookieOptions("/", null, 60, true, true, "None"),
            "Sun, 06 Nov 1994 08:49:37 GMT", true);
    auto setCookieEx = resEx.header("Set-Cookie");
    assert(setCookieEx.canFind("part=v%201") && setCookieEx.canFind("Expires=Sun, 06 Nov 1994 08:49:37 GMT")
            && setCookieEx.canFind("Partitioned"), setCookieEx);
    assertThrown!CwistException(resEx.setCookieEx("bad", "v", CookieOptions.init, null, true));
    res.deleteCookie("old");
    res.deleteCookie("scoped", CookieOptions("/app"));
    res.addSecurityHeaders();
    assert(res.header("X-Frame-Options") !is null);
    res.addHsts();
    assert(res.header("Strict-Transport-Security") !is null);
    res.altSvc("h3=\":443\"");
    auto wire = cast(string) res.serialize();
    assert(wire.startsWith("HTTP/1.1 201") && wire.canFind("\r\n\r\nmade"), wire);
    assert(res.stringify().canFind("made"));
    assertThrown!CwistException(res.header("Bad\0Name", "v"));
    assertThrown!CwistException(res.header("X-Split", "a\r\nb"));

    auto pinned = OwnedResponse.create();
    pinned.bodyPinned("zero copy".idup);
    assert(cast(const(char)[]) pinned.body == "zero copy");
    pinned.bodyPinned(null);
    assert(pinned.body.length == 0);
    pinned.bodyPinned("");
    assert(pinned.body.length == 0);
    pinned.body = "copied"; // runs the cleanup hook of the pinned body
    assert(cast(const(char)[]) pinned.body == "copied");
    static immutable borrowed = "static bytes";
    pinned.bodyBorrowed(borrowed);
    assert(pinned.body.length == borrowed.length);

    // Deferred responses reject reads and mutations to prevent races with completion.
    auto defRes = OwnedResponse.create();
    defRes.status = 200;
    defRes.view.raw.deferred = true;
    assert(defRes.isDeferred);
    assert(defRes.status == 0 && defRes.body is null && defRes.header("X-A") is null);
    assertThrown!CwistException(defRes.status = 201);
    assertThrown!CwistException(defRes.body = "late");
    assertThrown!CwistException(defRes.header("X-Late", "1"));
    assertThrown!CwistException(defRes.bodyPinned("late"));
    defRes.view.raw.deferred = false;

    auto arena = Arena.create();
    auto inArena = OwnedResponse.createIn(arena);
    inArena.send(200, "text/plain", "arena");
    assert((cast(string) inArena.serialize()).canFind("arena"));
    destroy(inArena);

    auto sse = OwnedResponse.create();
    sse.sseInit();
    sse.sseEvent(SseEvent("first\nsecond", "update", "42", 1500));
    sse.sseEvent(null, null, -1, "plain");
    sse.sseComment("ping");
    auto text = cast(const(char)[]) sse.body;
    assert(text == "id: 42\nevent: update\nretry: 1500\ndata: first\ndata: second\n\ndata: plain\n\n: ping\n\n", text.idup);
    assert(sse.header("Content-Type").startsWith("text/event-stream"));

    auto stream = OwnedResponse.create();
    assertThrown!CwistException(stream.streamWrite("early"));
    stream.streamBegin();
    stream.streamWrite("ab");
    stream.streamWrite("cde");
    stream.streamEnd();
    assertThrown!CwistException(stream.streamWrite("late"));
    auto chunked = cast(string) stream.serialize();
    assert(chunked.canFind("2\r\nab\r\n3\r\ncde\r\n0\r\n\r\n"), chunked);

    auto file = OwnedResponse.create();
    assertThrown!CwistException(file.sendFile("/nonexistent/cwist-d-test"));
    assert(file.sendFile(__FILE_FULL_PATH__, "text/x-d") > 0);

    auto redirect = OwnedResponse.create();
    auto nav = OwnedRequest.parse("POST /f HTTP/1.1\r\nHost: h\r\nContent-Length: 0\r\n\r\n");
    redirect.htmlRedirect(nav, "/done");
    assert(redirect.status == 303 && redirect.header("Location") == "/done");
    assertThrown!CwistException(redirect.htmlRedirect(nav, "/a\r\nb"));

    auto html = OwnedResponse.create();
    auto frag = OwnedRequest.parse("GET / HTTP/1.1\r\nHost: h\r\nHX-Request: true\r\n\r\n");
    html.setView(frag, cwist_html_element_create("p"));
    assert(cast(const(char)[]) html.body == "<p></p>", cast(const(char)[]) html.body);
    auto oob = cwist_html_element_create("div");
    cwist_html_element_add_attr(oob, "id", "side");
    html.addOob(frag, oob);
    assert((cast(const(char)[]) html.body).canFind(`id="side"`));
    assertThrown!CwistException(html.addOob(frag, cwist_html_element_create("div")));
    html.setHtml(cwist_html_element_create("main"), true);
    assert((cast(const(char)[]) html.body).startsWith("<!DOCTYPE html>"));
}
