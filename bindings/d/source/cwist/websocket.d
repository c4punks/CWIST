/**
 * WebSocket connections and frames.
 */
module cwist.websocket;

import cwist.base;
import cwist.c;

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

/// Borrowed WebSocket connection, valid for the handler call only.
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
}
