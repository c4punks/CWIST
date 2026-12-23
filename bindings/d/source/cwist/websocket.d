/**
 * WebSocket connections: the blocking API (`WebSocket`, used by `App.ws`
 * handlers), stand-alone upgrades of a socket (`OwnedWebSocket`), handshake
 * validation, and the non-blocking reactor API (`AsyncWebSocket`, used by
 * `App.wsAsync` handlers).
 */
module cwist.websocket;

import cwist.base;
import cwist.c;
import cwist.http;

/// A WebSocket message.
struct Frame
{
    cwist_ws_opcode_t opcode;
    immutable(ubyte)[] data;

    bool isText() const @safe pure
    {
        return opcode == CWIST_WS_FRAME_TEXT;
    }

    string text() const @trusted pure
    {
        return cast(string) data;
    }
}

/**
 * Borrowed WebSocket connection, valid for the handler call only. One
 * thread reads; sends from several threads must be serialized by the caller.
 */
struct WebSocket
{
    package cwist_websocket* raw;

    cwist_websocket* ptr() @safe pure
    {
        return raw;
    }

    /// Blocks for the next data frame. Returns false when the peer closed.
    bool receive(out Frame frame) @trusted
    {
        for (;;)
        {
            auto f = cwist_websocket_receive(raw);
            if (f is null)
                return false;
            scope (exit)
                cwist_websocket_frame_destroy(f);
            if (f.opcode == CWIST_WS_FRAME_TEXT || f.opcode == CWIST_WS_FRAME_BINARY)
            {
                frame = Frame(f.opcode, f.payload is null ? null : f.payload[0 .. f.payload_len].idup);
                return true;
            }
        }
    }

    /// Sends one message. Throws when the connection is gone.
    void send(cwist_ws_opcode_t opcode, scope const(void)[] data) @trusted
    {
        if (cwist_websocket_send(raw, opcode, cast(const(ubyte)*) data.ptr, data.length) < 0)
            throw new CwistException("cwist_websocket_send failed");
    }

    void sendText(scope const(char)[] text) @safe
    {
        send(CWIST_WS_FRAME_TEXT, text);
    }

    void sendBinary(scope const(ubyte)[] data) @safe
    {
        send(CWIST_WS_FRAME_BINARY, data);
    }

    /**
     * Sends one text or binary message as RFC 6455 fragments, one per
     * element of `parts`. After a failure the connection should be closed.
     */
    void sendFragments(cwist_ws_opcode_t opcode, scope const(ubyte[])[] parts) @trusted
    {
        auto frags = new cwist_ws_fragment[parts.length];
        foreach (i, p; parts)
        {
            frags[i].data = p.ptr;
            frags[i].len = p.length;
        }
        if (cwist_websocket_send_fragments(raw, opcode, frags.ptr, frags.length) != 0)
            throw new CwistException("cwist_websocket_send_fragments failed");
    }

    /**
     * Sends `data` as sequenced binary frames of at most `chunkSize` payload
     * bytes each; the peer reassembles them with `receiveSequenced`.
     */
    void sendSequenced(scope const(ubyte)[] data, ushort chunkSize) @trusted
    {
        if (cwist_websocket_send_sequenced(raw, data.ptr, data.length, chunkSize) != 0)
            throw new CwistException("cwist_websocket_send_sequenced failed");
    }

    /// Receives one sequenced message; null when the connection ended first.
    immutable(ubyte)[] receiveSequenced() @trusted
    {
        size_t len;
        auto p = cwist_websocket_receive_sequenced(raw, &len);
        if (p is null)
            return null;
        scope (exit)
            cwist_free(p);
        return len ? p[0 .. len].idup : (new immutable(ubyte)[1])[0 .. 0];
    }

    /**
     * The upgrade request (method, path, query, headers, parameters; no
     * body), valid as long as the connection. Read only.
     */
    Request request() @trusted
    {
        return Request(cast(cwist_http_request*) cwist_websocket_request(raw));
    }

    /// Sends a close frame and closes the socket.
    void close() @trusted
    {
        cwist_websocket_close(raw);
    }
}

/**
 * Validates an upgrade request and fills `res` with the 101 reply (or 403 /
 * 426), without sending anything. `origins` null applies the default Origin
 * check; otherwise it is the allow-list (exact origins, "same-origin", "*").
 * Returns true when `res` carries the 101 reply.
 */
bool wsUpgradeResponse(Request req, Response res, scope const(string)[] origins = null) @trusted
{
    if (res.isDeferred)
        return false;
    if (origins is null)
        return cwist_websocket_upgrade_response(req.ptr, res.ptr);
    return cwist_websocket_upgrade_response_ex(req.ptr, res.ptr, czArray(origins), origins.length);
}

/**
 * A WebSocket made by upgrading a connected socket yourself (outside
 * `App.ws`). Owns the C context; not copyable. The socket `fd` stays the
 * caller's to close after this is destroyed.
 */
struct OwnedWebSocket
{
    WebSocket view;
    alias view this;

    @disable this(this);

    /**
     * Performs the handshake on `fd` for the parsed request `req` and sends
     * the 101 reply; on refusal sends 403 or 426 and throws. `origins` as in
     * `wsUpgradeResponse`.
     */
    static OwnedWebSocket upgrade(Request req, int fd, scope const(string)[] origins = null) @system
    {
        OwnedWebSocket w;
        w.view.raw = origins is null ? cwist_websocket_upgrade(req.ptr, fd)
            : cwist_websocket_upgrade_ex(req.ptr, fd, czArray(origins), origins.length);
        if (w.view.raw is null)
            throw new CwistException("WebSocket upgrade refused");
        return w;
    }

    ~this() @trusted
    {
        if (view.raw !is null)
        {
            cwist_websocket_destroy(view.raw);
            view.raw = null;
        }
    }
}

/// Result of `AsyncWebSocket.send`.
enum WsSendResult
{
    queued, /// sent or queued
    backpressure, /// the per-connection queue is full; nothing was queued
}

/**
 * A connection on the non-blocking (reactor) WebSocket path. A view valid
 * during the `App.wsAsync` callback that received it; use it on the reactor
 * thread only.
 */
struct AsyncWebSocket
{
    package cwist_websocket_async* raw;

    cwist_websocket_async* ptr() @safe pure
    {
        return raw;
    }

    /// Sends one message without blocking. Throws when the connection failed.
    WsSendResult send(cwist_ws_opcode_t opcode, scope const(void)[] data) @trusted
    {
        const rc = cwist_websocket_async_send(raw, opcode, cast(const(ubyte)*) data.ptr, data.length);
        if (rc == CWIST_WEBSOCKET_ASYNC_SEND_BACKPRESSURE)
            return WsSendResult.backpressure;
        if (rc != 0)
            throw new CwistException("cwist_websocket_async_send failed");
        return WsSendResult.queued;
    }

    WsSendResult sendText(scope const(char)[] text) @safe
    {
        return send(CWIST_WS_FRAME_TEXT, text);
    }

    WsSendResult sendBinary(scope const(ubyte)[] data) @safe
    {
        return send(CWIST_WS_FRAME_BINARY, data);
    }

    /// Starts the close handshake; the connection is released after the callback returns.
    void close() @trusted
    {
        cwist_websocket_async_close(raw);
    }

    /// The upgrade request, valid as long as the connection. Read only.
    Request request() @trusted
    {
        return Request(cast(cwist_http_request*) cwist_websocket_async_request(raw));
    }
}

/// Called on the reactor thread for each complete message.
alias WsAsyncHandler = void delegate(AsyncWebSocket ws, Frame frame);
/// Called on the reactor thread when a connection opened or is about to go away.
alias WsAsyncEvent = void delegate(AsyncWebSocket ws);

package struct WsAsyncHooks
{
    WsAsyncHandler message;
    WsAsyncEvent open;
    WsAsyncEvent close;
}

private void wsAsyncEvent(cwist_websocket_async* ws, void* ctx, bool opening) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
    {
        auto hooks = &(cast(Box!WsAsyncHooks*) ctx).fn;
        auto dg = opening ? hooks.open : hooks.close;
        if (dg !is null)
            dg(AsyncWebSocket(ws));
    }
    catch (Throwable)
    {
        // No error path for a notification: the exception is dropped.
    }
}

package extern (C) void wsAsyncOpenTrampoline(cwist_websocket_async* ws, void* ctx) nothrow
{
    wsAsyncEvent(ws, ctx, true);
}

package extern (C) void wsAsyncCloseTrampoline(cwist_websocket_async* ws, void* ctx) nothrow
{
    wsAsyncEvent(ws, ctx, false);
}

package extern (C) void wsAsyncTrampoline(cwist_websocket_async* ws, cwist_ws_frame* frame, void* ctx) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
    {
        Frame f;
        if (frame !is null)
        {
            f = Frame(frame.opcode, frame.payload is null ? null : frame.payload[0 .. frame.payload_len].idup);
            cwist_websocket_frame_destroy(frame);
            frame = null;
        }
        (cast(Box!WsAsyncHooks*) ctx).fn.message(AsyncWebSocket(ws), f);
    }
    catch (Throwable)
    {
        // A failing callback closes the connection: the C-level error path.
        try
        {
            if (frame !is null)
                cwist_websocket_frame_destroy(frame);
            cwist_websocket_async_close(ws);
        }
        catch (Throwable)
        {
        }
    }
}

unittest
{
    auto req = OwnedRequest.parse("GET /chat?room=1 HTTP/1.1\r\nHost: example.test\r\nUpgrade: websocket\r\n"
            ~ "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
            ~ "Sec-WebSocket-Version: 13\r\nOrigin: https://app.example\r\n\r\n");
    auto ok = OwnedResponse.create();
    assert(wsUpgradeResponse(req, ok, ["https://app.example"]));
    assert(ok.status == 101 && ok.header("Sec-WebSocket-Accept") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
    auto refused = OwnedResponse.create();
    assert(!wsUpgradeResponse(req, refused, ["https://other.example"]));
    assert(refused.status == 403);
    // Default check: an Origin that is not the request's own host is refused.
    auto dflt = OwnedResponse.create();
    assert(!wsUpgradeResponse(req, dflt));
}

unittest
{
    import core.sys.posix.sys.socket : AF_UNIX, SOCK_STREAM, socketpair;
    import core.sys.posix.unistd : close, read, write;
    import std.algorithm : canFind, startsWith;
    import std.exception : assertThrown;

    // A stand-alone upgrade over a socket pair, with a hand-written client.
    int[2] sv;
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    scope (exit)
    {
        close(sv[0]);
        close(sv[1]);
    }
    auto req = OwnedRequest.parse("GET /chat?room=7 HTTP/1.1\r\nHost: example.test\r\nUpgrade: websocket\r\n"
            ~ "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
            ~ "Sec-WebSocket-Version: 13\r\n\r\n");
    {
        auto ws = OwnedWebSocket.upgrade(req, sv[0], ["*"]);
        char[1024] buf;
        auto n = read(sv[1], buf.ptr, buf.length);
        assert(n > 0 && buf[0 .. n].startsWith("HTTP/1.1 101"), buf[0 .. n].idup);
        assert(ws.request.queryParam("room") == "7" && ws.request.path == "/chat");

        // Client -> server: one masked text frame "hi".
        static immutable ubyte[8] hi = [0x81, 0x82, 1, 2, 3, 4, 'h' ^ 1, 'i' ^ 2, ];
        assert(write(sv[1], hi.ptr, hi.length) == hi.length);
        Frame f;
        assert(ws.receive(f) && f.isText && f.text == "hi");

        // Server -> client: fragments arrive as TEXT(fin=0), CONT, CONT(fin=1).
        ws.sendFragments(CWIST_WS_FRAME_TEXT, [cast(const(ubyte)[]) "ab", cast(const(ubyte)[]) "cd", cast(const(ubyte)[]) "e"]);
        ubyte[64] raw;
        size_t got;
        while (got < 11)
        {
            n = read(sv[1], raw.ptr + got, raw.length - got);
            assert(n > 0);
            got += n;
        }
        assert(raw[0 .. 11] == [0x01, 2, 'a', 'b', 0x00, 2, 'c', 'd', 0x80, 1, 'e'], "fragment framing");
        ws.sendBinary([1, 2, 3]);
        n = read(sv[1], raw.ptr, raw.length);
        assert(n == 5 && raw[0 .. 5] == [0x82, 3, 1, 2, 3]);

        // Sequenced frames: sent in chunks, each an independent binary frame.
        ws.sendSequenced([10, 20, 30, 40, 50], 2);
        ubyte[] echoed;
        size_t frames;
        while (frames < 3)
        {
            n = read(sv[1], raw.ptr, raw.length);
            assert(n > 0);
            // Send each frame back as a client would: masked (with a zero key).
            for (size_t i = 0; i < n;)
            {
                assert(raw[i] == 0x82 && raw[i + 1] < 126);
                const len = raw[i + 1];
                ubyte[6] head = [0x82, cast(ubyte)(0x80 | len), 0, 0, 0, 0];
                echoed ~= head[] ~ raw[i + 2 .. i + 2 + len];
                i += 2 + len;
                frames++;
            }
        }
        assert(write(sv[1], echoed.ptr, echoed.length) == echoed.length);
        assert(ws.receiveSequenced() == [10, 20, 30, 40, 50]);
        ws.close();
        assertThrown!CwistException(ws.sendText("after close"));
    }
    // A request that is not an upgrade is refused.
    auto plain = OwnedRequest.parse("GET / HTTP/1.1\r\nHost: h\r\n\r\n");
    assertThrown!CwistException(OwnedWebSocket.upgrade(plain, sv[0]));
}
