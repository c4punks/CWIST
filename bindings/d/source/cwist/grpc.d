/**
 * gRPC over HTTP/2: service methods on an `App`, the single-connection
 * `GrpcClient`, the load-balancing `GrpcChannel`, the message framing
 * helpers and a small protobuf wire reader and writer.
 *
 * Messages are opaque serialized bytes on both sides.
 */
module cwist.grpc;

import cwist.app : App;
import cwist.base;
import cwist.c;
import cwist.http;

/// gRPC status codes.
enum GrpcStatus : cwist_grpc_status_t
{
    ok = CWIST_GRPC_OK,
    cancelled = CWIST_GRPC_CANCELLED,
    unknown = CWIST_GRPC_UNKNOWN,
    invalidArgument = CWIST_GRPC_INVALID_ARGUMENT,
    deadlineExceeded = CWIST_GRPC_DEADLINE_EXCEEDED,
    notFound = CWIST_GRPC_NOT_FOUND,
    alreadyExists = CWIST_GRPC_ALREADY_EXISTS,
    permissionDenied = CWIST_GRPC_PERMISSION_DENIED,
    resourceExhausted = CWIST_GRPC_RESOURCE_EXHAUSTED,
    failedPrecondition = CWIST_GRPC_FAILED_PRECONDITION,
    aborted = CWIST_GRPC_ABORTED,
    outOfRange = CWIST_GRPC_OUT_OF_RANGE,
    unimplemented = CWIST_GRPC_UNIMPLEMENTED,
    internal = CWIST_GRPC_INTERNAL,
    unavailable = CWIST_GRPC_UNAVAILABLE,
    dataLoss = CWIST_GRPC_DATA_LOSS,
    unauthenticated = CWIST_GRPC_UNAUTHENTICATED,
}

/**
 * Thrown by a service handler to end the call with a status other than OK,
 * and by `GrpcStream.recv` when the call was cancelled or timed out.
 */
class GrpcException : CwistException
{
    GrpcStatus status;

    this(GrpcStatus status, string message, string file = __FILE__, size_t line = __LINE__) @safe pure nothrow
    {
        super(message, file, line);
        this.status = status;
    }
}

/// One length-prefixed gRPC message; `data` borrows from the decoded buffer.
struct GrpcMessage
{
    bool compressed;
    const(ubyte)[] data;
}

/// Status and message of a finished call.
struct GrpcOutcome
{
    GrpcStatus status;
    string message;

    bool ok() const @safe pure nothrow @nogc
    {
        return status == GrpcStatus.ok;
    }
}

/// Result of a unary call: the outcome and the response message (null when none came).
struct GrpcReply
{
    GrpcOutcome outcome;
    alias outcome this;
    ubyte[] response;
}

/// A C string for a status message, or null when it cannot be one.
private const(char)* messageZ(scope const(char)[] s) nothrow @trusted
{
    try
        return s.length ? cz(s) : null;
    catch (Throwable)
        return null;
}

private const(ubyte)[] bytesOf(const(cwist_grpc_message)* m) nothrow @nogc @system
{
    return m is null || m.data is null ? null : m.data[0 .. m.len];
}

// --- Server ----------------------------------------------------------------------------

/**
 * Handles a unary call: gets the request message, returns the response
 * message. Throw `GrpcException` for a status other than OK; any other
 * exception ends the call with INTERNAL. `message` is valid during the
 * call only.
 */
alias GrpcUnaryHandler = const(ubyte)[] delegate(Request req, const(ubyte)[] message);

/// Handles a streaming call on its own thread; see `GrpcStream`.
alias GrpcStreamHandler = void delegate(GrpcStream stream);

/**
 * A streaming call inside its handler: valid until the handler returns,
 * for the handler's thread only. A handler that returns without `close`
 * ends the call with OK; one that throws ends it with the exception's
 * status (INTERNAL unless it is a `GrpcException`).
 */
struct GrpcStream
{
    private cwist_grpc_stream* raw;

    cwist_grpc_stream* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    /// The request that opened the call (path, metadata).
    Request request() @trusted
    {
        return Request(raw.req);
    }

    /**
     * Waits for the next request message. Returns false once the client
     * half-closed. Throws `GrpcException` when the call was cancelled, its
     * deadline passed or the transport failed. `message` is valid until
     * the next `recv`.
     */
    bool recv(out const(ubyte)[] message) @trusted
    {
        cwist_grpc_message m;
        const rc = cwist_grpc_stream_recv(raw, &m);
        if (rc == 1)
        {
            message = bytesOf(&m);
            return true;
        }
        if (rc == 0)
            return false;
        auto status = cast(GrpcStatus) raw.status;
        if (status == GrpcStatus.ok)
            status = GrpcStatus.cancelled;
        throw new GrpcException(status, raw.status_message is null ? "call cancelled" : cstr(raw.status_message).idup);
    }

    /// Sends one response message; false when the call is closed or the transport failed.
    bool send(scope const(void)[] payload) @trusted
    {
        return cwist_grpc_stream_send(raw, payload.ptr, payload.length) == 0;
    }

    /// Ends the call with `status`.
    void close(GrpcStatus status = GrpcStatus.ok, scope const(char)[] message = null) @trusted
    {
        cwist_grpc_stream_close(raw, status, messageZ(message));
    }

    bool closed() @trusted
    {
        return raw.closed != 0;
    }

    /// True when the client cancelled or the deadline passed.
    bool cancelled() @trusted
    {
        return cwist_grpc_stream_cancelled(raw) != 0;
    }

    /// Milliseconds left until the deadline; `ulong.max` without one.
    ulong deadlineRemainingMs() @trusted
    {
        return cwist_grpc_stream_deadline_remaining_ms(raw);
    }

    /// Asks the client to wait `ms` before a retry; negative: do not retry.
    void retryPushback(int ms) @trusted
    {
        cwist_grpc_stream_set_retry_pushback(raw, ms);
    }
}

private extern (C) void unaryTrampoline(cwist_http_request* req, cwist_http_response* res,
        const(cwist_grpc_message)* message, void* ctx) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
    {
        auto reply = (cast(Box!GrpcUnaryHandler*) ctx).fn(Request(req), bytesOf(message));
        cwist_grpc_set_response(res, CWIST_GRPC_OK, null, reply.ptr, reply.length);
    }
    catch (GrpcException e)
    {
        try
            cwist_grpc_set_error(res, e.status == GrpcStatus.ok ? CWIST_GRPC_UNKNOWN : e.status, messageZ(e.msg));
        catch (Throwable)
        {
        }
    }
    catch (Throwable)
    {
        try
            cwist_grpc_set_error(res, CWIST_GRPC_INTERNAL, "handler failed");
        catch (Throwable)
        {
        }
    }
}

private extern (C) void streamTrampoline(cwist_grpc_stream* stream, void* ctx) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    auto status = CWIST_GRPC_OK;
    const(char)* message;
    try
        (cast(Box!GrpcStreamHandler*) ctx).fn(GrpcStream(stream));
    catch (GrpcException e)
    {
        status = e.status;
        message = messageZ(e.msg);
    }
    catch (Throwable)
    {
        status = CWIST_GRPC_INTERNAL;
        message = "handler failed";
    }
    try
    {
        if (!stream.closed)
            cwist_grpc_stream_close(stream, status, message);
    }
    catch (Throwable)
    {
    }
}

/**
 * Registers a unary method `/<service>/<method>`. Serve the app with
 * HTTP/2 (`useHttp2` or `useHttps2`). The handler runs on server threads,
 * several at once. It is released when the method is unregistered or
 * registered again, or the app is destroyed, once the calls that are
 * running have finished.
 */
ref App grpcUnary(return ref App app, scope const(char)[] service, scope const(char)[] method,
        GrpcUnaryHandler handler) @trusted
{
    if (handler is null)
        throw new CwistException("handler is null");
    auto s = cz(service);
    auto m = cz(method);
    // On failure C has already run the release hook.
    if (cwist_app_grpc_unary_ex(app.ptr, s, m, &unaryTrampoline, rootBox(handler), &releaseBox) != 0)
        throw new CwistException("cannot register gRPC method");
    return app;
}

/// Registers a streaming method (client, server or bidirectional streaming); lifetime as for `grpcUnary`.
ref App grpcStream(return ref App app, scope const(char)[] service, scope const(char)[] method,
        GrpcStreamHandler handler) @trusted
{
    if (handler is null)
        throw new CwistException("handler is null");
    auto s = cz(service);
    auto m = cz(method);
    // On failure C has already run the release hook.
    if (cwist_app_grpc_stream_ex(app.ptr, s, m, &streamTrampoline, rootBox(handler), &releaseBox) != 0)
        throw new CwistException("cannot register gRPC method");
    return app;
}

/**
 * Removes a method: new calls get UNIMPLEMENTED, running calls finish and
 * the handler is released after the last of them. Returns false when it was
 * not registered.
 */
bool grpcUnregister(ref App app, scope const(char)[] service, scope const(char)[] method) @trusted
{
    return cwist_app_grpc_unregister(app.ptr, cz(service), cz(method), null) == 0;
}

/// Registers the standard `grpc.health.v1.Health` service.
ref App grpcHealth(return ref App app) @trusted
{
    enforceCwist(cwist_app_grpc_health(app.ptr) == 0, "cannot register the gRPC health service");
    return app;
}

/// Sets the health of `service` ("" is the server as a whole).
void grpcHealthStatus(ref App app, scope const(char)[] service, bool serving) @trusted
{
    enforceCwist(cwist_app_grpc_health_set_status(app.ptr, cz(service), serving ? 1 : 0) == 0,
            "gRPC health service is not registered");
}

/// Active health Watch calls; -1 when the health service is not registered.
int grpcHealthWatchers(ref App app) @trusted
{
    return cwist_app_grpc_health_watchers(app.ptr);
}

/// Registers the `grpc.reflection.v1alpha.ServerReflection` service.
ref App grpcReflection(return ref App app) @trusted
{
    enforceCwist(cwist_app_grpc_reflection(app.ptr) == 0, "cannot register gRPC reflection");
    return app;
}

/// Request metadata by name (case-insensitive); null when absent. Borrowed from `req`.
const(char)[] grpcMetadata(Request req, scope const(char)[] key) @trusted
{
    return cstr(cwist_grpc_metadata_get(req.ptr, cz(key)));
}

/// Decodes a binary (`-bin`) metadata value; false when absent or not valid base64.
bool grpcMetadataBinary(Request req, scope const(char)[] key, out ubyte[] value) @trusted
{
    auto k = cz(key);
    auto buf = new ubyte[256];
    size_t n;
    auto rc = cwist_grpc_metadata_get_binary(req.ptr, k, buf.ptr, buf.length, &n);
    if (rc == -2)
    {
        buf = new ubyte[n];
        rc = cwist_grpc_metadata_get_binary(req.ptr, k, buf.ptr, buf.length, &n);
    }
    if (rc != 0)
        return false;
    value = buf[0 .. n];
    return true;
}

/// Parses a `grpc-timeout` value such as "100m" into milliseconds. Throws when malformed.
ulong grpcParseTimeout(scope const(char)[] value) @trusted
{
    ulong ms;
    enforceCwist(cwist_grpc_parse_timeout(cz(value), &ms) == 0, "malformed grpc-timeout");
    return ms;
}

// --- Framing -----------------------------------------------------------------------------

/// Wraps `payload` in the 5-byte gRPC message frame.
ubyte[] grpcEncode(scope const(void)[] payload, bool compressed = false) @trusted
{
    ubyte* out_;
    size_t n;
    enforceCwist(cwist_grpc_encode_message(payload.ptr, payload.length, compressed ? 1 : 0, &out_, &n) == 0,
            "cwist_grpc_encode_message failed");
    scope (exit)
        cwistFree(out_);
    return out_[0 .. n].dup;
}

/// Decodes a buffer that holds exactly one frame. `data` borrows from `frame`.
GrpcMessage grpcDecode(return scope const(ubyte)[] frame) @trusted
{
    cwist_grpc_message m;
    enforceCwist(cwist_grpc_decode_message(frame.ptr, frame.length, &m) == 0, "malformed gRPC frame");
    return GrpcMessage(m.compressed != 0, bytesOf(&m));
}

/**
 * Decodes the frame at `offset` of concatenated frames and advances
 * `offset`. False at the end of the buffer; throws on a truncated frame.
 */
bool grpcDecodeNext(return scope const(ubyte)[] frames, ref size_t offset, out GrpcMessage message) @trusted
{
    if (offset >= frames.length)
        return false;
    cwist_grpc_message m;
    enforceCwist(cwist_grpc_decode_next_message(frames.ptr, frames.length, &offset, &m) == 0, "truncated gRPC frame");
    message = GrpcMessage(m.compressed != 0, bytesOf(&m));
    return true;
}

/**
 * Incremental frame decoder for data that arrives in arbitrary pieces.
 * Non-copyable; not thread-safe.
 */
struct GrpcDecoder
{
    private cwist_grpc_decoder raw;
    private bool live;

    @disable this(this);

    /// A decoder that rejects messages above `maxMessageSize` bytes.
    static GrpcDecoder create(size_t maxMessageSize) @trusted
    {
        GrpcDecoder d;
        cwist_grpc_decoder_init(&d.raw, maxMessageSize);
        d.live = true;
        return d;
    }

    ~this() @trusted
    {
        if (live)
        {
            cwist_grpc_decoder_destroy(&raw);
            live = false;
        }
    }

    /**
     * Feeds a piece of the stream; `onMessage` runs for every frame it
     * completes (the message is valid during the call). Throws on a
     * malformed or oversized frame; an exception from `onMessage` stops
     * the feed and is rethrown.
     */
    void feed(scope const(void)[] data, scope void delegate(GrpcMessage) onMessage) @trusted
    {
        static struct State
        {
            void delegate(GrpcMessage) fn;
            Throwable failure;
        }

        static extern (C) int each(void* ctx, const(cwist_grpc_message)* m) nothrow
        {
            auto st = cast(State*) ctx;
            try
            {
                st.fn(GrpcMessage(m.compressed != 0, bytesOf(m)));
                return 0;
            }
            catch (Throwable t)
            {
                st.failure = t;
                return 1;
            }
        }

        enforceCwist(live, "gRPC decoder is not initialized");
        auto st = State(cast(void delegate(GrpcMessage)) onMessage);
        const rc = cwist_grpc_decoder_feed(&raw, data.ptr, data.length, &each, &st);
        if (st.failure !is null)
            throw st.failure;
        enforceCwist(rc == 0, "malformed or oversized gRPC frame");
    }
}

// --- Client -------------------------------------------------------------------------------

/// Settings of a `GrpcClient` connection.
struct GrpcClientOptions
{
    string authority; /// :authority; null = host:port
    bool tls; /// false = h2c cleartext, true = TLS with ALPN h2
    bool verifyPeer = true; /// TLS: verify certificate and host name
    ulong connectTimeoutMs; /// 0 = 10000
    string tlsServerName; /// TLS: SNI name; null = the connect host
}

/**
 * A call on a `GrpcClient`. Owns the C call; non-copyable. Close it (or
 * let it go out of scope) before its client is closed.
 */
struct GrpcCall
{
    private cwist_grpc_call* raw;

    @disable this(this);

    ~this() @trusted
    {
        close();
    }

    private cwist_grpc_call* live() @safe
    {
        if (raw is null)
            throw new CwistException("gRPC call is closed");
        return raw;
    }

    /// Waits for the response headers; false when the call ended first.
    bool awaitHeaders() @trusted
    {
        const rc = cwist_grpc_call_await_headers(live());
        enforceCwist(rc >= 0, "cwist_grpc_call_await_headers failed");
        return rc == 0;
    }

    /// True once response headers arrived.
    bool committed() @trusted
    {
        return cwist_grpc_call_committed(live()) != 0;
    }

    /// True when the server provably never ran the call (safe to retry).
    bool refused() @trusted
    {
        return cwist_grpc_call_refused(live()) != 0;
    }

    /// The server's retry pushback, when it sent one; negative: do not retry.
    bool retryPushback(out int ms) @trusted
    {
        return cwist_grpc_call_retry_pushback_ms(live(), &ms) == 1;
    }

    /// The status known so far (OK until trailers arrive).
    GrpcStatus status() @trusted
    {
        return cast(GrpcStatus) cwist_grpc_call_status(live());
    }

    /**
     * Receives the next response message; false when the stream ended
     * (then `finish` tells how). `message` is valid until the next `recv`
     * or `close`. Throws on a transport or protocol error.
     */
    bool recv(out const(ubyte)[] message) @trusted
    {
        cwist_grpc_message m;
        const rc = cwist_grpc_call_recv(live(), &m);
        enforceCwist(rc >= 0, "gRPC transport error");
        if (rc == 0)
            return false;
        message = bytesOf(&m);
        return true;
    }

    /// Waits for the trailers and returns the final status.
    GrpcOutcome finish() @trusted
    {
        const(char)* msg;
        const st = cwist_grpc_call_finish(live(), &msg);
        return GrpcOutcome(cast(GrpcStatus) st, cstr(msg).idup);
    }

    /// Aborts the call (RST_STREAM) unless it already ended.
    void cancel() @trusted
    {
        cwist_grpc_call_cancel(live());
    }

    /// Releases the call. Idempotent.
    void close() @trusted
    {
        if (raw !is null)
        {
            cwist_grpc_call_destroy(raw);
            raw = null;
        }
    }
}

/**
 * One HTTP/2 connection to a gRPC server, one active call at a time. Not
 * thread-safe. Non-copyable.
 */
struct GrpcClient
{
    private cwist_grpc_client* raw;

    @disable this(this);

    /// Connects and completes the HTTP/2 handshake. Throws on failure.
    static GrpcClient connect(scope const(char)[] host, ushort port, GrpcClientOptions options = GrpcClientOptions.init) @trusted
    {
        auto o = zeroed!cwist_grpc_client_options;
        o.authority = czOpt(options.authority);
        o.use_tls = options.tls ? 1 : 0;
        o.verify_peer = options.verifyPeer ? 1 : -1;
        o.connect_timeout_ms = options.connectTimeoutMs;
        o.tls_server_name = czOpt(options.tlsServerName);
        GrpcClient c;
        c.raw = cwist_grpc_client_connect(cz(host), port, &o);
        if (c.raw is null)
            throw new CwistException("gRPC connect failed");
        return c;
    }

    ~this() @trusted
    {
        close();
    }

    cwist_grpc_client* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    private cwist_grpc_client* live() @safe
    {
        if (raw is null)
            throw new CwistException("gRPC client is closed");
        return raw;
    }

    /// True when the connection can no longer start calls.
    bool dead() @trusted
    {
        return cwist_grpc_client_dead(live()) != 0;
    }

    /**
     * Starts a call to `method` ("/package.Service/Method") with one
     * request message; covers unary and server-streaming methods.
     * `timeoutMs` 0 means no deadline. `previousAttempts`, when not zero,
     * is announced to the server for retry accounting. Throws when the
     * call cannot start, for example while another one is open.
     */
    GrpcCall call(scope const(char)[] method, scope const(void)[] request, ulong timeoutMs = 0, uint previousAttempts = 0) @trusted
    {
        GrpcCall c;
        c.raw = previousAttempts == 0 ? cwist_grpc_call_start(live(), cz(method), request.ptr, request.length,
                timeoutMs) : cwist_grpc_call_start_ex(live(), cz(method), request.ptr, request.length, timeoutMs,
                previousAttempts);
        if (c.raw is null)
            throw new CwistException("cannot start gRPC call");
        return c;
    }

    /**
     * A unary call: the first response message and the final status. A
     * failed call is reported through the status, not thrown.
     */
    GrpcReply unary(scope const(char)[] method, scope const(void)[] request, ulong timeoutMs = 0) @trusted
    {
        auto c = call(method, request, timeoutMs);
        GrpcReply r;
        cwist_grpc_message m;
        // A transport error is not thrown here: finish() reports it as the call's status.
        if (cwist_grpc_call_recv(c.raw, &m) == 1)
            r.response = bytesOf(&m).dup;
        r.outcome = c.finish();
        return r;
    }

    /// Closes the connection. Idempotent.
    void close() @trusted
    {
        if (raw !is null)
        {
            cwist_grpc_client_close(raw);
            raw = null;
        }
    }
}

// --- Channel ------------------------------------------------------------------------------

/// Load-balancing policy of a channel.
enum GrpcLbPolicy : cwist_grpc_lb_policy
{
    pickFirst = CWIST_GRPC_LB_PICK_FIRST,
    roundRobin = CWIST_GRPC_LB_ROUND_ROBIN,
}

/// Connectivity state of a channel.
enum GrpcChannelState : cwist_grpc_channel_state
{
    idle = CWIST_GRPC_CHANNEL_IDLE,
    connecting = CWIST_GRPC_CHANNEL_CONNECTING,
    ready = CWIST_GRPC_CHANNEL_READY,
    transientFailure = CWIST_GRPC_CHANNEL_TRANSIENT_FAILURE,
    shutdown = CWIST_GRPC_CHANNEL_SHUTDOWN,
}

/// Retry policy (gRFC A6). `maxAttempts` below 2 leaves retries off.
struct GrpcRetryPolicy
{
    uint maxAttempts; /// including the first attempt; clamped to 5
    ulong initialBackoffMs = 100;
    ulong maxBackoffMs = 1000;
    double backoffMultiplier = 2.0;
    GrpcStatus[] retryableStatuses;
}

/// Retry throttling (gRFC A6). `maxTokens` 0 leaves throttling off.
struct GrpcRetryThrottle
{
    double maxTokens = 0;
    double tokenRatio = 0;
}

/// Settings of a `GrpcChannel`.
struct GrpcChannelOptions
{
    string authority; /// :authority; null = the target host:port
    bool tls;
    bool verifyPeer = true;
    ulong connectTimeoutMs; /// 0 = 10000
    GrpcLbPolicy lbPolicy = GrpcLbPolicy.pickFirst;
    GrpcRetryPolicy retry;
    GrpcRetryThrottle throttle;
    ulong perRpcBufferLimit; /// 0 = 256 KiB; larger requests are never retried
    bool waitForReady; /// wait for a ready backend until the deadline instead of failing fast
}

/// A call through a `GrpcChannel`. Non-copyable; close it before the channel.
struct GrpcChannelCall
{
    private cwist_grpc_channel_call* raw;

    @disable this(this);

    ~this() @trusted
    {
        close();
    }

    private cwist_grpc_channel_call* live() @safe
    {
        if (raw is null)
            throw new CwistException("gRPC call is closed");
        return raw;
    }

    /// As `GrpcCall.recv`.
    bool recv(out const(ubyte)[] message) @trusted
    {
        cwist_grpc_message m;
        const rc = cwist_grpc_channel_call_recv(live(), &m);
        enforceCwist(rc >= 0, "gRPC transport error");
        if (rc == 0)
            return false;
        message = bytesOf(&m);
        return true;
    }

    GrpcOutcome finish() @trusted
    {
        const(char)* msg;
        const st = cwist_grpc_channel_call_finish(live(), &msg);
        return GrpcOutcome(cast(GrpcStatus) st, cstr(msg).idup);
    }

    void cancel() @trusted
    {
        cwist_grpc_channel_call_cancel(live());
    }

    /// RPC attempts made so far (transparent retries not counted).
    uint attempts() @trusted
    {
        return cwist_grpc_channel_call_attempts(live());
    }

    /// Releases the call. Idempotent.
    void close() @trusted
    {
        if (raw !is null)
        {
            cwist_grpc_channel_call_destroy(raw);
            raw = null;
        }
    }
}

/**
 * A client channel: resolves a target into backends, balances calls over
 * them and retries per policy. Calls on one channel may run from several
 * threads. Non-copyable.
 */
struct GrpcChannel
{
    private cwist_grpc_channel* raw;

    @disable this(this);

    /**
     * Resolves `target` ("dns:host:port", "ipv4:a:p,b:p", "ipv6:...",
     * or "host:port") and creates the channel; backends connect lazily.
     * Throws when the target is invalid or resolves to nothing.
     */
    static GrpcChannel connect(scope const(char)[] target, GrpcChannelOptions options = GrpcChannelOptions.init) @trusted
    {
        auto o = zeroed!cwist_grpc_channel_options;
        o.authority = czOpt(options.authority);
        o.use_tls = options.tls ? 1 : 0;
        o.verify_peer = options.verifyPeer ? 1 : -1;
        o.connect_timeout_ms = options.connectTimeoutMs;
        o.lb_policy = options.lbPolicy;
        o.per_rpc_buffer_limit = options.perRpcBufferLimit;
        o.wait_for_ready = options.waitForReady ? 1 : 0;
        auto policy = zeroed!cwist_grpc_retry_policy;
        if (options.retry.maxAttempts >= 2)
        {
            policy.max_attempts = options.retry.maxAttempts;
            policy.initial_backoff_ms = options.retry.initialBackoffMs;
            policy.max_backoff_ms = options.retry.maxBackoffMs;
            policy.backoff_multiplier = options.retry.backoffMultiplier;
            foreach (s; options.retry.retryableStatuses)
            {
                enforceCwist(cast(uint) s <= cast(uint) GrpcStatus.unauthenticated,
                        "invalid gRPC retry status code");
                policy.retryable_status_mask |= 1u << cast(uint) s;
            }
            o.retry_policy = &policy;
        }
        auto throttle = zeroed!cwist_grpc_retry_throttle;
        if (options.throttle.maxTokens > 0)
        {
            throttle.max_tokens = options.throttle.maxTokens;
            throttle.token_ratio = options.throttle.tokenRatio;
            o.retry_throttle = &throttle;
        }
        GrpcChannel c;
        c.raw = cwist_grpc_channel_connect(cz(target), &o);
        if (c.raw is null)
            throw new CwistException("invalid or unresolvable gRPC target");
        return c;
    }

    ~this() @trusted
    {
        close();
    }

    cwist_grpc_channel* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    private cwist_grpc_channel* live() @safe
    {
        if (raw is null)
            throw new CwistException("gRPC channel is closed");
        return raw;
    }

    GrpcChannelState state() @trusted
    {
        return cast(GrpcChannelState) cwist_grpc_channel_get_state(live());
    }

    /// Applies a JSON service config; on a validation error nothing changes and this throws.
    void applyServiceConfig(scope const(char)[] json) @trusted
    {
        enforceCwist(cwist_grpc_channel_apply_service_config_json(live(), cz(json)) == 0, "invalid gRPC service config");
    }

    /**
     * Starts a call; `timeoutMs` is the deadline shared by every attempt.
     * The returned call already carries the outcome of the retry policy.
     */
    GrpcChannelCall call(scope const(char)[] method, scope const(void)[] request, ulong timeoutMs = 0) @trusted
    {
        GrpcChannelCall c;
        c.raw = cwist_grpc_channel_call_start(live(), cz(method), request.ptr, request.length, timeoutMs);
        if (c.raw is null)
            throw new CwistException("cannot start gRPC call");
        return c;
    }

    /// A unary call: the response message and the final status.
    GrpcReply unary(scope const(char)[] method, scope const(void)[] request, ulong timeoutMs = 0) @trusted
    {
        ubyte* response;
        size_t n;
        char* message;
        const st = cwist_grpc_channel_unary(live(), cz(method), request.ptr, request.length, timeoutMs, &response, &n,
                &message);
        GrpcReply r;
        r.outcome.status = cast(GrpcStatus) st;
        if (message !is null)
            r.outcome.message = takeCString(message);
        if (response !is null)
        {
            r.response = response[0 .. n].dup;
            cwistFree(response);
        }
        return r;
    }

    /// Closes every backend connection. Idempotent.
    void close() @trusted
    {
        if (raw !is null)
        {
            cwist_grpc_channel_close(raw);
            raw = null;
        }
    }
}

// --- Protobuf wire format ---------------------------------------------------------------------

/// Protobuf wire types.
enum PbWireType : cwist_pb_wire_type_t
{
    varint = CWIST_PB_VARINT,
    fixed64 = CWIST_PB_64BIT,
    len = CWIST_PB_LEN,
    fixed32 = CWIST_PB_32BIT,
}

/// ZigZag coding for `sint` fields.
ulong pbZigzagEncode(long value) @trusted
{
    return cwist_pb_zigzag_encode(value);
}

/// ditto
long pbZigzagDecode(ulong value) @trusted
{
    return cwist_pb_zigzag_decode(value);
}

/**
 * Builds a protobuf message field by field. Usable from its `.init`
 * state; owns its buffer; non-copyable. Every method throws when the
 * buffer cannot grow or the field number is out of range.
 */
struct PbWriter
{
    private cwist_pb_writer raw;

    @disable this(this);

    ~this() @trusted
    {
        cwist_pb_writer_free(&raw);
    }

    private ref PbWriter done(int rc) return @safe
    {
        enforceCwist(rc == 0, "protobuf write failed");
        return this;
    }

    /// The message so far; valid until the next write.
    const(ubyte)[] data() return @trusted
    {
        return raw.data is null ? null : raw.data[0 .. raw.len];
    }

    /// Drops the content and the buffer.
    void clear() @trusted
    {
        cwist_pb_writer_free(&raw);
        cwist_pb_writer_init(&raw);
    }

    /// Makes room for `extra` more bytes.
    ref PbWriter reserve(size_t extra) return @trusted
    {
        return done(cwist_pb_writer_reserve(&raw, extra));
    }

    ref PbWriter uint64(uint field, ulong value) return @trusted
    {
        return done(cwist_pb_write_uint64_field(&raw, field, value));
    }

    ref PbWriter int64(uint field, long value) return @trusted
    {
        return done(cwist_pb_write_int64_field(&raw, field, value));
    }

    /// A `sint64` field (ZigZag coded).
    ref PbWriter sint64(uint field, long value) return @trusted
    {
        return done(cwist_pb_write_uint64_field(&raw, field, cwist_pb_zigzag_encode(value)));
    }

    ref PbWriter boolean(uint field, bool value) return @trusted
    {
        return done(cwist_pb_write_bool_field(&raw, field, value ? 1 : 0));
    }

    ref PbWriter fixed32(uint field, uint value) return @trusted
    {
        return done(cwist_pb_write_fixed32_field(&raw, field, value));
    }

    ref PbWriter fixed64(uint field, ulong value) return @trusted
    {
        return done(cwist_pb_write_fixed64_field(&raw, field, value));
    }

    ref PbWriter float32(uint field, float value) return @trusted
    {
        return done(cwist_pb_write_float_field(&raw, field, value));
    }

    ref PbWriter float64(uint field, double value) return @trusted
    {
        return done(cwist_pb_write_double_field(&raw, field, value));
    }

    /// A `bytes` field, or an embedded message that is already serialized.
    ref PbWriter bytes(uint field, scope const(void)[] value) return @trusted
    {
        return done(cwist_pb_write_bytes_field(&raw, field, value.ptr, value.length));
    }

    /// A `string` field; the text may contain NUL.
    ref PbWriter text(uint field, scope const(char)[] value) return @trusted
    {
        return done(cwist_pb_write_bytes_field(&raw, field, value.ptr, value.length));
    }

    /// Low level: a field key.
    ref PbWriter key(uint field, PbWireType type) return @trusted
    {
        return done(cwist_pb_write_key(&raw, field, type));
    }

    /// Low level: a bare varint.
    ref PbWriter varint(ulong value) return @trusted
    {
        return done(cwist_pb_write_varint(&raw, value));
    }

    /// Low level: four little-endian bytes.
    ref PbWriter raw32(uint value) return @trusted
    {
        return done(cwist_pb_write_raw32(&raw, value));
    }

    /// Low level: eight little-endian bytes.
    ref PbWriter raw64(ulong value) return @trusted
    {
        return done(cwist_pb_write_raw64(&raw, value));
    }
}

/// One decoded field; `bytes` borrows from the reader's input.
struct PbField
{
    uint number;
    PbWireType wireType;
    ulong varint; /// value of a varint field
    const(ubyte)[] bytes; /// payload of a length-delimited or fixed-width field

    const(char)[] text() const @trusted pure nothrow @nogc
    {
        return cast(const(char)[]) bytes;
    }

    long sint64() const @trusted
    {
        return cwist_pb_zigzag_decode(varint);
    }

    uint fixed32() const @safe pure
    {
        import std.bitmanip : littleEndianToNative;

        if (bytes.length != 4)
            throw new CwistException("not a 32-bit field");
        ubyte[4] b = bytes[0 .. 4];
        return littleEndianToNative!uint(b);
    }

    ulong fixed64() const @safe pure
    {
        import std.bitmanip : littleEndianToNative;

        if (bytes.length != 8)
            throw new CwistException("not a 64-bit field");
        ubyte[8] b = bytes[0 .. 8];
        return littleEndianToNative!ulong(b);
    }

    float float32() const @trusted pure
    {
        auto v = fixed32();
        return *cast(float*)&v;
    }

    double float64() const @trusted pure
    {
        auto v = fixed64();
        return *cast(double*)&v;
    }
}

/// Reads the fields of a protobuf message; the input must outlive the reader.
struct PbReader
{
    private cwist_pb_reader raw;

    this(return scope const(ubyte)[] data) @trusted
    {
        cwist_pb_reader_init(&raw, data.ptr, data.length);
    }

    /// Reads the next field; false at the end. Throws on malformed input.
    bool next(out PbField field) @trusted
    {
        cwist_pb_field f;
        const rc = cwist_pb_read_field(&raw, &f);
        enforceCwist(rc >= 0, "malformed protobuf message");
        if (rc == 0)
            return false;
        enforceCwist(cwist_pb_skip_field(&raw, &f) == 0, "malformed protobuf message");
        field = PbField(f.number, cast(PbWireType) f.wire_type, f.varint, f.bytes is null ? null : f.bytes[0 .. f.len]);
        return true;
    }

    /// Low level: reads a bare varint.
    ulong varint() @trusted
    {
        ulong v;
        enforceCwist(cwist_pb_read_varint(&raw, &v) == 0, "malformed varint");
        return v;
    }
}

unittest
{
    // Protobuf round trip.
    PbWriter w;
    w.uint64(1, 150).int64(2, -2).sint64(3, -3).boolean(4, true).fixed32(5, 0xdeadbeef).fixed64(6, ulong.max)
        .float32(7, 1.5f).float64(8, -2.25).bytes(9, cast(const(ubyte)[])[0, 1, 2]).text(10, "h\0i").reserve(64);
    PbWriter inner;
    inner.key(1, PbWireType.varint).varint(7).key(2, PbWireType.fixed32).raw32(9).key(3, PbWireType.fixed64).raw64(10);
    w.bytes(11, inner.data);
    assert(throws({ PbWriter bad; bad.uint64(0, 1); }));

    auto r = PbReader(w.data);
    PbField f;
    assert(r.next(f) && f.number == 1 && f.wireType == PbWireType.varint && f.varint == 150);
    assert(r.next(f) && f.number == 2 && cast(long) f.varint == -2);
    assert(r.next(f) && f.number == 3 && f.sint64 == -3);
    assert(r.next(f) && f.number == 4 && f.varint == 1);
    assert(r.next(f) && f.number == 5 && f.fixed32 == 0xdeadbeef);
    assert(throws({ f.fixed64; }));
    assert(r.next(f) && f.number == 6 && f.fixed64 == ulong.max);
    assert(r.next(f) && f.number == 7 && f.float32 == 1.5f);
    assert(r.next(f) && f.number == 8 && f.float64 == -2.25);
    assert(r.next(f) && f.number == 9 && f.bytes == [0, 1, 2]);
    assert(r.next(f) && f.number == 10 && f.text == "h\0i");
    assert(r.next(f) && f.number == 11 && f.wireType == PbWireType.len);
    auto ir = PbReader(f.bytes);
    PbField g;
    assert(ir.next(g) && g.varint == 7);
    assert(ir.next(g) && g.fixed32 == 9);
    assert(ir.next(g) && g.fixed64 == 10);
    assert(!ir.next(g));
    assert(!r.next(f));
    auto vr = PbReader([0x96, 0x01]);
    assert(vr.varint == 150);
    assert(throws({ auto t = PbReader([0x0a, 0x05, 0x01]); PbField x; t.next(x); }));
    assert(pbZigzagDecode(pbZigzagEncode(-12345)) == -12345 && pbZigzagEncode(-1) == 1);
    w.clear();
    assert(w.data.length == 0);

    // Framing.
    auto frame = grpcEncode("abc");
    assert(frame.length == 8 && frame[4] == 3);
    auto m = grpcDecode(frame);
    assert(!m.compressed && cast(const(char)[]) m.data == "abc");
    assert(throws({ grpcDecode(frame[0 .. 6]); }));
    auto two = frame ~ grpcEncode("de", true);
    size_t off;
    GrpcMessage n;
    assert(grpcDecodeNext(two, off, n) && n.data.length == 3);
    assert(grpcDecodeNext(two, off, n) && n.compressed && cast(const(char)[]) n.data == "de");
    assert(!grpcDecodeNext(two, off, n));
    off = 0;
    assert(throws({ GrpcMessage x; grpcDecodeNext(two[0 .. 7], off, x); }));

    auto dec = GrpcDecoder.create(16);
    string[] seen;
    foreach (i; 0 .. two.length) // one byte at a time
        dec.feed(two[i .. i + 1], (GrpcMessage msg) { seen ~= (cast(const(char)[]) msg.data).idup; });
    assert(seen == ["abc", "de"]);
    // A failing callback surfaces as its own exception.
    bool own;
    try
        dec.feed(frame, (GrpcMessage msg) { throw new Exception("stop"); });
    catch (CwistException)
        own = false;
    catch (Exception e)
        own = e.msg == "stop";
    assert(own);
    auto small = GrpcDecoder.create(2);
    assert(throws({ small.feed(frame, (GrpcMessage msg) {}); }));
    assert(throws({ GrpcDecoder none; none.feed(frame, (GrpcMessage msg) {}); }));

    assert(grpcParseTimeout("100m") == 100 && grpcParseTimeout("2S") == 2000);
    assert(throws({ grpcParseTimeout("soon"); }));

    // Registration and in-process dispatch of a unary method.
    auto app = App.create();
    app.grpcUnary("t.Svc", "Echo", (Request req, const(ubyte)[] msg) => msg);
    app.grpcUnary("t.Svc", "Fail", delegate const(ubyte)[](Request req, const(ubyte)[] msg) {
        throw new GrpcException(GrpcStatus.notFound, "no such thing");
    });
    app.grpcUnary("t.Svc", "Boom", delegate const(ubyte)[](Request req, const(ubyte)[] msg) {
        throw new Exception("bug");
    });
    app.grpcStream("t.Svc", "Count", (GrpcStream s) {
        const(ubyte)[] msg;
        size_t count;
        while (s.recv(msg))
            count++;
        s.send([cast(ubyte) count]);
    });
    assert(throws({ app.grpcUnary("", "X", (Request req, const(ubyte)[] msg) => msg); }));
    assert(app.grpcHealthWatchers == -1);
    assert(throws({ app.grpcHealthStatus("", true); }));
    app.grpcHealth().grpcReflection();
    app.grpcHealthStatus("t.Svc", true);
    assert(app.grpcHealthWatchers == 0);

    static string grpcRequest(string path, const(ubyte)[] frames)
    {
        import std.conv : to;

        return "POST " ~ path ~ " HTTP/1.1\r\nHost: h\r\nContent-Type: application/grpc\r\nTE: trailers\r\n"
            ~ "X-Trace-Bin: AQID\r\ngrpc-timeout: 5S\r\nContent-Length: " ~ frames.length.to!string ~ "\r\n\r\n" ~ cast(
                    string) frames;
    }

    {
        auto req = OwnedRequest.parse(grpcRequest("/t.Svc/Echo", frame));
        auto res = OwnedResponse.create();
        app.dispatch(req, res);
        assert(res.header("grpc-status") == "0", res.header("grpc-status").idup);
        assert(cast(const(char)[]) grpcDecode(cast(const(ubyte)[]) res.body).data == "abc");
        assert(grpcMetadata(req, "te") == "trailers" && grpcMetadata(req, "missing") is null);
        ubyte[] bin;
        assert(grpcMetadataBinary(req, "x-trace-bin", bin) && bin == [1, 2, 3]);
        assert(!grpcMetadataBinary(req, "x-none-bin", bin));
    }
    {
        auto req = OwnedRequest.parse(grpcRequest("/t.Svc/Fail", frame));
        auto res = OwnedResponse.create();
        app.dispatch(req, res);
        assert(res.header("grpc-status") == "5" && res.header("grpc-message") == "no such thing");
    }
    {
        auto req = OwnedRequest.parse(grpcRequest("/t.Svc/Boom", frame));
        auto res = OwnedResponse.create();
        app.dispatch(req, res);
        assert(res.header("grpc-status") == "13");
    }
    {
        auto req = OwnedRequest.parse(grpcRequest("/t.Svc/Count", frame ~ grpcEncode("de")));
        auto res = OwnedResponse.create();
        app.dispatch(req, res);
        assert(res.header("grpc-status") == "0", res.header("grpc-status").idup);
        assert(grpcDecode(cast(const(ubyte)[]) res.body).data == [2]);
    }
    assert(app.grpcUnregister("t.Svc", "Echo"));
    assert(!app.grpcUnregister("t.Svc", "Echo"));
    {
        auto req = OwnedRequest.parse(grpcRequest("/t.Svc/Echo", frame));
        auto res = OwnedResponse.create();
        app.dispatch(req, res);
        assert(res.header("grpc-status") == "12");
    }

    // Client side negatives: nothing listens there.
    assert(throws({ auto c = GrpcClient.connect("127.0.0.1", 1, GrpcClientOptions(null, false, true, 300)); }));
    assert(throws({ auto ch = GrpcChannel.connect("ipv4:999.999.999.999:1"); }));
    auto ch = GrpcChannel.connect("ipv4:127.0.0.1:1", GrpcChannelOptions(null, false, true, 300));
    assert(ch.state == GrpcChannelState.idle);
    assert(throws({ ch.applyServiceConfig("{not json"); }));
    ch.applyServiceConfig(`{"loadBalancingConfig":[{"round_robin":{}}]}`);
    auto failed = ch.unary("/t.Svc/Echo", "x", 500);
    assert(failed.status == GrpcStatus.unavailable && failed.response is null, failed.message);
    ch.close();
    ch.close();
    assert(throws({ ch.state; }));
}
