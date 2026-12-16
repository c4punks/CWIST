/**
 * Work package 3 over real sockets: non-blocking WebSocket routes, GraphQL
 * over HTTP, graphql-ws subscriptions, the live message runtime.
 */
module t_realtime;

import app;
import cwist;

import core.atomic : atomicLoad, atomicOp;
import core.thread : Thread;
import core.time : dur;
import std.algorithm : canFind, startsWith;
import std.conv : to;
import std.json : JSONValue, parseJSON;
import std.socket;
import std.stdio : writeln;

/// Reads the HTTP reply head of an upgrade from `s`.
string readHead(Socket s)
{
    char[] head;
    ubyte[1] c;
    while (!head.canFind("\r\n\r\n"))
    {
        recvExact(s, c[]);
        head ~= cast(char) c[0];
    }
    return head.idup;
}

Socket wsConnect(ushort port, string path, string extra = "")
{
    auto s = new TcpSocket();
    s.setOption(SocketOptionLevel.SOCKET, SocketOption.RCVTIMEO, dur!"seconds"(5));
    s.connect(new InternetAddress("127.0.0.1", port));
    s.send("GET " ~ path ~ " HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n" ~
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n" ~ extra ~ "\r\n");
    auto head = readHead(s);
    assert(head.startsWith("HTTP/1.1 101"), head);
    return s;
}

void wsSendText(Socket s, string text)
{
    s.send(maskedFrame(0x81, cast(const(ubyte)[]) text));
}

string wsReadText(Socket s)
{
    ubyte h0;
    auto p = readFrame(s, h0);
    assert((h0 & 0x0f) == 1, "expected a text frame");
    return cast(string) p;
}

bool closedByPeer(Socket s)
{
    ubyte[16] buf;
    for (;;)
    {
        auto n = s.receive(buf[]);
        if (n == 0)
            return true;
        if (n < 0 && interrupted())
            continue;
        if (n < 0)
            return false;
        if ((buf[0] & 0x0f) == 8) // close frame; EOF follows
            continue;
    }
}

void testWsAsync()
{
    shared int messages, opened, closed;
    auto srv = Server.start((ref App app) {
        string prefix = "async:";
        app.wsAsync("/hooks", (AsyncWebSocket ws, Frame f) { ws.sendText("echo:" ~ f.text); }, (AsyncWebSocket ws) {
            atomicOp!"+="(opened, 1);
            ws.sendText("welcome"); // sending is allowed from the open hook
        }, (AsyncWebSocket ws) {
            atomicOp!"+="(closed, 1);
            throw new Exception("close hook failed"); // dropped
        });
        app.wsAsync("/a", (AsyncWebSocket ws, Frame f) {
            atomicOp!"+="(messages, 1);
            if (f.text == "who")
                ws.sendText(prefix ~ ws.request.queryParam("name"));
            else if (f.text == "bye")
                ws.close();
            else if (f.text == "throw")
                throw new Exception("callback failed");
            else if (f.isText)
                assert(ws.sendText(prefix ~ f.text) == WsSendResult.queued);
            else
                ws.sendBinary(f.data);
        });
        app.wsAllowOrigins("/a", ["*"]);
    });
    scope (exit)
        srv.stop();

    auto s = wsConnect(srv.port, "/a?name=d");
    wsSendText(s, "hello");
    assert(wsReadText(s) == "async:hello");
    wsSendText(s, "who");
    assert(wsReadText(s) == "async:d");
    s.send(maskedFrame(0x82, [1, 2, 3]));
    ubyte h0;
    assert(readFrame(s, h0) == [1, 2, 3] && h0 == 0x82);
    wsSendText(s, "bye");
    assert(closedByPeer(s), "close() from the callback must end the connection");
    s.close();

    // A throwing callback closes the connection instead of unwinding into C.
    auto t = wsConnect(srv.port, "/a");
    wsSendText(t, "throw");
    assert(closedByPeer(t));
    t.close();
    assert(atomicLoad(messages) == 5);
    // The server still serves after both.
    auto u = wsConnect(srv.port, "/a");
    wsSendText(u, "again");
    assert(wsReadText(u) == "async:again");
    u.close();

    // Open and close hooks run once per connection, around its messages.
    foreach (round; 0 .. 2)
    {
        auto h = wsConnect(srv.port, "/hooks");
        assert(wsReadText(h) == "welcome");
        wsSendText(h, "x");
        assert(wsReadText(h) == "echo:x");
        h.close();
    }
    foreach (attempt; 0 .. 200)
    {
        if (atomicLoad(closed) == 2)
            break;
        Thread.sleep(dur!"msecs"(25));
    }
    assert(atomicLoad(opened) == 2 && atomicLoad(closed) == 2);
    writeln("ok: non-blocking WebSocket route (send, request, close, failing callback, open and close hooks)");
}

void testGraphql()
{
    import core.sys.posix.sys.socket : AF_UNIX, SOCK_STREAM, socketpair;

    auto schema = GraphqlSchema.create();
    schema.addQuery("version", (JSONValue args, JSONValue vars) => JSONValue("4.5"));
    auto srv = Server.start((ref App app) {
        app.post("/graphql", (Request req, Response res) { schema.serve(req, res); });
    });
    enum q = `{"query":"{ version }"}`;
    auto r = parse(rawRequest(srv.port, "POST /graphql HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
            ~ "Content-Length: " ~ q.length.to!string ~ "\r\nConnection: close\r\n\r\n" ~ q));
    srv.stop();
    assert(r.status == 200 && parseJSON(r.body)["data"]["version"].str == "4.5", r.body);

    // graphql-ws: a socket pair upgraded by hand and driven by our own reactor.
    auto gws = GraphqlWs.create(schema);
    shared int subscribes;
    gws.addSubscription("ticks", (JSONValue args, JSONValue vars) {
        atomicOp!"+="(subscribes, 1);
        if (!args.isNull && "room" in args && args["room"].str == "closed")
            return null; // rejected
        return ["ticks:" ~ (args.isNull ? "all" : args["room"].str)];
    });
    auto reactor = Reactor.create();
    auto runner = new Thread({ reactor.run(); });
    runner.start();

    int[2] sv;
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    auto client = new Socket(cast(socket_t) sv[1], AddressFamily.UNIX);
    client.setOption(SocketOptionLevel.SOCKET, SocketOption.RCVTIMEO, dur!"seconds"(5));
    auto up = OwnedRequest.parse("GET /graphql HTTP/1.1\r\nHost: h\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            ~ "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n"
            ~ "Sec-WebSocket-Protocol: graphql-transport-ws\r\n\r\n");
    assert(GraphqlWs.upgrade(up, sv[0], ["*"]));
    auto head = readHead(client);
    assert(head.canFind("101") && head.canFind("graphql-transport-ws"), head);
    gws.attach(sv[0], reactor, null, 2000);

    wsSendText(client, `{"type":"connection_init"}`);
    assert(parseJSON(wsReadText(client))["type"].str == "connection_ack");
    wsSendText(client, `{"id":"1","type":"subscribe","payload":{"query":"subscription { ticks(room: \"a\") }"}}`);
    wsSendText(client, `{"type":"ping"}`);
    assert(parseJSON(wsReadText(client))["type"].str == "pong");
    assert(atomicLoad(subscribes) == 1);
    assert(graphqlPublish("ticks:other", JSONValue(0)) == 0);
    assert(graphqlPublish("ticks:a", JSONValue(["n": JSONValue(7)])) == 1);
    auto next = parseJSON(wsReadText(client));
    assert(next["type"].str == "next" && next["id"].str == "1", next.toString);
    assert(next["payload"]["data"]["ticks"]["n"].integer == 7, next.toString);

    // A rejected operation gets an error message and the connection stays open.
    wsSendText(client, `{"id":"2","type":"subscribe","payload":{"query":"subscription { ticks(room: \"closed\") }"}}`);
    assert(parseJSON(wsReadText(client))["type"].str == "error");
    wsSendText(client, `{"id":"1","type":"complete"}`);
    wsSendText(client, `{"type":"ping"}`);
    assert(parseJSON(wsReadText(client))["type"].str == "pong");
    assert(graphqlPublish("ticks:a", JSONValue(1)) == 0);

    // A second connection through the default-timeout attach.
    int[2] sv2;
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv2) == 0);
    auto client2 = new Socket(cast(socket_t) sv2[1], AddressFamily.UNIX);
    client2.setOption(SocketOptionLevel.SOCKET, SocketOption.RCVTIMEO, dur!"seconds"(5));
    gws.attach(sv2[0], reactor);
    wsSendText(client2, `{"type":"connection_init"}`);
    assert(parseJSON(wsReadText(client2))["type"].str == "connection_ack");

    client.close();
    client2.close();
    Thread.sleep(dur!"msecs"(100)); // the reactor sees both EOFs
    reactor.stop();
    runner.join();
    reactor.close();

    // The same endpoint as an app route: no reactor or upgrade code here.
    {
        auto wsSrv = Server.start((ref App app) { app.graphqlWs("/subs", gws); });
        auto plain = parse(rawRequest(wsSrv.port, "GET /subs HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\n"
                ~ "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                ~ "Sec-WebSocket-Version: 13\r\nConnection: close\r\n\r\n"));
        assert(plain.status == 400, plain.head); // the subprotocol was not offered
        auto sub = wsConnect(wsSrv.port, "/subs", "Sec-WebSocket-Protocol: graphql-transport-ws\r\n");
        wsSendText(sub, `{"type":"connection_init"}`);
        assert(parseJSON(wsReadText(sub))["type"].str == "connection_ack");
        wsSendText(sub, `{"id":"9","type":"subscribe","payload":{"query":"subscription { ticks(room: \"app\") }"}}`);
        wsSendText(sub, `{"type":"ping"}`);
        assert(parseJSON(wsReadText(sub))["type"].str == "pong");
        assert(graphqlPublish("ticks:app", JSONValue(["n": JSONValue(3)])) == 1);
        auto viaApp = parseJSON(wsReadText(sub));
        assert(viaApp["type"].str == "next" && viaApp["id"].str == "9" && viaApp["payload"]["data"]["ticks"]["n"].integer == 3,
                viaApp.toString);
        sub.close();
        Thread.sleep(dur!"msecs"(100)); // the worker sees the EOF before it stops
        wsSrv.stop();
    }
    gws.close();
    schema.close();
    writeln("ok: GraphQL over HTTP; graphql-ws on a Reactor and as an app route (subscribe, publish, reject, complete)");
}

void testLiveMsg()
{
    shared int connects, disconnects;
    const port = freePort();
    auto live = LiveMsg.create(LiveConfig(LiveTransport.webSocket, LiveCodec.json, port, 0, "/live", null, false,
            (LivePeer peer, LiveMessage msg, LiveReply reply) {
            auto m = msg.json;
            if (m["op"].str == "echo")
            {
                reply.setJson(JSONValue(["echo": m["text"]]));
                return true;
            }
            if (m["op"].str == "broadcast")
            {
                size_t n;
                peer.runtime.foreachPeer((LivePeer p) { n++; p.sendJson(JSONValue(["note": m["text"]])); });
                auto scratch = peer.alloc(16);
                assert(scratch.length == 16);
                reply.setJson(JSONValue(["peers": JSONValue(n)]));
                return true;
            }
            if (m["op"].str == "throw")
                throw new Exception("handler failed");
            return false; // "quiet": no reply
        }, (LivePeer peer) { atomicOp!"+="(connects, 1); peer.sendJson(JSONValue(["hello": JSONValue(true)])); },
            (LivePeer peer) { atomicOp!"+="(disconnects, 1); }));
    auto runner = new Thread({ live.run(); });
    runner.start();

    Socket s;
    foreach (attempt; 0 .. 200)
    {
        try
        {
            s = wsConnect(port, "/live");
            break;
        }
        catch (Throwable)
            Thread.sleep(dur!"msecs"(25));
    }
    assert(s !is null, "live message runtime did not come up");
    assert(parseJSON(wsReadText(s))["hello"].boolean);
    wsSendText(s, `{"op":"echo","text":"hi"}`);
    assert(parseJSON(wsReadText(s))["echo"].str == "hi");
    wsSendText(s, `{"op":"quiet"}`);
    wsSendText(s, `{"op":"throw"}`);
    wsSendText(s, `{"op":"broadcast","text":"all"}`);
    // The push to every peer (this one included) is queued before the reply.
    assert(parseJSON(wsReadText(s))["note"].str == "all");
    assert(parseJSON(wsReadText(s))["peers"].integer == 1);
    s.close();
    foreach (i; 0 .. 200)
    {
        if (atomicLoad(disconnects) == 1)
            break;
        Thread.sleep(dur!"msecs"(10));
    }
    assert(atomicLoad(connects) == 1 && atomicLoad(disconnects) == 1);
    shutdown();
    runner.join();
    live.close();
    live.close();

    // Raw codec replies, and WebRTC with external signaling (no listener).
    enum offer = "v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\na=group:BUNDLE 0\r\n"
        ~ "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\nc=IN IP4 0.0.0.0\r\n"
        ~ "a=ice-ufrag:offrfrag\r\na=ice-pwd:offpassword0123456789012\r\n"
        ~ "a=fingerprint:sha-256 AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:"
        ~ "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99\r\n"
        ~ "a=setup:active\r\na=mid:0\r\na=sctp-port:5000\r\na=max-message-size:262144\r\n";
    auto rtc = LiveMsg.create(LiveConfig(LiveTransport.webRtc, LiveCodec.raw, 0, 0, null, null, true,
            (LivePeer peer, LiveMessage msg, LiveReply reply) { reply.write(msg.bytes); return true; }));
    auto answer = rtc.runtime.webrtcOffer(offer);
    assert(answer.canFind("a=setup:passive"), answer);
    bool refused;
    try
        rtc.runtime.webrtcOffer("not sdp");
    catch (CwistException)
        refused = true;
    assert(refused);
    rtc.close();

    const rawPort = freePort();
    auto rawLive = LiveMsg.create(LiveConfig(LiveTransport.webSocket, LiveCodec.raw, rawPort, 0, null, null, false,
            (LivePeer peer, LiveMessage msg, LiveReply reply) {
            peer.send("pushed");
            reply.write("got ");
            reply.write(msg.bytes);
            return true;
        }));
    auto rawRunner = new Thread({ rawLive.run(); });
    rawRunner.start();
    Socket rs;
    foreach (attempt; 0 .. 200)
    {
        try
        {
            rs = wsConnect(rawPort, "/");
            break;
        }
        catch (Throwable)
            Thread.sleep(dur!"msecs"(25));
    }
    assert(rs !is null);
    rs.send(maskedFrame(0x82, cast(const(ubyte)[]) "abc"));
    ubyte h0;
    assert(cast(string) readFrame(rs, h0) == "pushed" && h0 == 0x82);
    assert(cast(string) readFrame(rs, h0) == "got abc");
    rs.close();
    shutdown();
    rawRunner.join();
    rawLive.close();
    writeln("ok: live message runtime (JSON and raw codecs, push, broadcast, external WebRTC signaling)");
}
