/**
 * Real-socket tests for the D binding: each use case starts a CWIST server
 * on a free port, talks to it over loopback (or curl for TLS), and stops
 * it with cwist.shutdown(). CWIST keeps server state per process, so the
 * cases run one after another.
 */
module app;

import cwist;

import core.atomic : atomicExchange, atomicLoad, atomicOp, atomicStore, cas;
import core.thread : Thread;
import core.time : dur, MonoTime;
import std.algorithm : canFind, endsWith, startsWith;
import std.conv : to;
import std.exception : collectException, enforce;
import std.file : mkdirRecurse, tempDir, write;
import std.format : format;
import std.path : buildPath, dirName;
import std.process : execute;
import std.socket;
import std.stdio : writeln;
import std.string : indexOf, toLower;

enum certDir = __FILE_FULL_PATH__.dirName.dirName.dirName.dirName.dirName ~ "/example/othello-web";

/// True when the last socket call was interrupted by a signal (the D GC pauses threads with one).
bool interrupted()
{
    import core.stdc.errno : EINTR, errno;

    return errno == EINTR;
}

/// Probe the server's wildcard address. Port zero lets the kernel choose.
ushort freePort(ushort port = 0)
{
    auto s = new TcpSocket();
    scope (exit)
        s.close();
    s.bind(new InternetAddress("0.0.0.0", port));
    return (cast(InternetAddress) s.localAddress).port;
}

/// Raw HTTP/1.1 exchange over a fresh connection ("Connection: close").
string rawRequest(ushort port, string request)
{
    auto s = new TcpSocket();
    scope (exit)
        s.close();
    s.setOption(SocketOptionLevel.SOCKET, SocketOption.RCVTIMEO, dur!"seconds"(5));
    s.connect(new InternetAddress("127.0.0.1", port));
    s.send(request);
    char[] all;
    char[4096] buf;
    for (;;)
    {
        auto n = s.receive(buf[]);
        if (n < 0 && interrupted())
            continue;
        if (n <= 0)
            break;
        all ~= buf[0 .. n];
    }
    return all.idup;
}

struct Reply
{
    int status;
    string head;
    string body;
}

Reply parse(string raw)
{
    Reply r;
    if (raw.length < 12)
        return r;
    r.status = raw[9 .. 12].to!int;
    auto sep = raw.indexOf("\r\n\r\n");
    r.head = sep < 0 ? raw : raw[0 .. sep];
    r.body = sep < 0 ? null : raw[sep + 4 .. $];
    return r;
}

Reply get(ushort port, string path, string extra = "")
{
    return parse(rawRequest(port, "GET " ~ path ~ " HTTP/1.1\r\nHost: localhost\r\n" ~ extra ~ "Connection: close\r\n\r\n"));
}

/// Builds the app in a new thread, listens, and stops it on scope exit.
struct Server
{
    ushort port;
    Thread thread;

    static Server start(void delegate(ref App) setup, bool tls = false,
            void delegate(ref App, ushort) run = null)
    {
        import core.stdc.errno : EADDRINUSE;

        Server s;
        shared ushort candidate = freePort();
        s.thread = new Thread({
            auto app = App.create();
            app.get("/ping", (Request, Response res) { res.body = "pong"; });
            setup(app);
            const port = atomicLoad(candidate);
            if (!port)
                return; // timed out during setup
            if (run !is null)
                return run(app, port);
            try
                app.listen(port);
            catch (CwistException e)
            {
                // App.listen reports all startup errors alike. Retry once only
                // if another socket took this port, without repeating setup.
                auto err = collectException!SocketOSException(freePort(port));
                if (err is null || err.errorCode != EADDRINUSE)
                    throw e;
                const next = freePort();
                if (!cas(&candidate, port, next))
                    throw e;
                app.listen(next);
            }
        });
        s.thread.start();
        const deadline = MonoTime.currTime + dur!"seconds"(10);
        for (;;)
        {
            if (!s.thread.isRunning)
            {
                s.thread.join(); // propagate setup and listen failures
                throw new Exception("server exited during startup");
            }
            // Wait for our listener before probing. Clearing the candidate
            // prevents a retry after the server has started or timed out.
            if (!s.port && atomicLoad(g_cwist_listen_fd) >= 0)
                s.port = atomicExchange(&candidate, ushort(0));
            try
            {
                if (s.port && (tls ? curlGet(s.port, "/ping") == "pong" : get(s.port, "/ping").body == "pong"))
                    break;
            }
            catch (Exception)
            {
            }
            if (MonoTime.currTime >= deadline)
            {
                atomicStore(candidate, ushort(0));
                scope (exit)
                    shutdownReset(); // setup may have timed out before listen
                s.stop();
                throw new Exception("server did not come up");
            }
            Thread.sleep(dur!"msecs"(25));
        }
        return s;
    }

    void stop()
    {
        shutdown();
        thread.join();
    }
}

void testHttpRoutes()
{
    shared int mwCalls;
    auto srv = Server.start((ref App app) {
        app.use((Request req, Response res, Next next) {
            atomicOp!"+="(mwCalls, 1);
            if (req.header("X-Deny").length)
            {
                res.send(403, "text/plain", "denied");
                return;
            }
            res.header("X-Mw", "1");
            next();
        });
        app.get("/users/:id", (Request req, Response res) {
            res.send(200, "text/plain", format("user=%s q=%s ua=%s", req.pathParam("id"),
                req.queryParam("q"), req.header("user-agent")));
        });
        app.post("/echo", (Request req, Response res) {
            res.status = 201;
            res.body = req.body;
        });
        app.put("/m", (Request req, Response res) { res.body = "put"; });
        app.delete_("/m", (Request req, Response res) { res.body = "delete"; });
        app.patch("/m", (Request req, Response res) { res.body = "patch"; });
        app.route(Method.get, "/named", (Request req, Response res) {
            res.body = "named";
        }, CWIST_ENDPOINT_DEFAULT, "named-route");
        app.get("/throws", (Request, Response) { throw new Exception("boom"); });
        app.onError(404, (Request req, Response res, int status) {
            res.send(status, "text/plain", "custom 404 for " ~ req.path);
        });
        app.onError((Request req, Response res, int status) {
            res.send(status, "text/plain", "global " ~ status.to!string);
        });
    });
    scope (exit)
        srv.stop();

    auto r = get(srv.port, "/users/42?q=a%20b", "User-Agent: dtest\r\n");
    assert(r.status == 200 && r.body == "user=42 q=a b ua=dtest", r.body);
    assert(r.head.toLower.canFind("x-mw: 1"), r.head);

    r = parse(rawRequest(srv.port, "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nConnection: close\r\n\r\nab\0cd"));
    assert(r.status == 201 && r.body == "ab\0cd", r.body);

    foreach (m; ["PUT", "DELETE", "PATCH"])
    {
        r = parse(rawRequest(srv.port, m ~ " /m HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"));
        assert(r.status == 200 && r.body == m.toLower, m ~ ": " ~ r.body);
    }
    assert(get(srv.port, "/named").body == "named");

    r = get(srv.port, "/users/1", "X-Deny: 1\r\n");
    assert(r.status == 403 && r.body == "denied");

    r = get(srv.port, "/throws");
    assert(r.status == 500, r.head);

    r = get(srv.port, "/missing");
    assert(r.status == 404 && r.body == "custom 404 for /missing", r.body);
    r = parse(rawRequest(srv.port, "POST /named HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"));
    assert(r.status == 405 && r.body == "global 405", r.body);
    assert(atomicLoad(mwCalls) >= 6);
    writeln("ok: HTTP/1.1 routes, params, body, middleware, error handlers");
}

void testStaticFiles()
{
    auto dir = buildPath(tempDir, "cwist-d-static-" ~ freePort().to!string);
    mkdirRecurse(dir);
    write(buildPath(dir, "hello.txt"), "static hello");
    auto srv = Server.start((ref App app) {
        app.staticDir("/files", dir, "public, max-age=60");
    });
    scope (exit)
        srv.stop();
    auto r = get(srv.port, "/files/hello.txt");
    assert(r.status == 200 && r.body == "static hello", r.head);
    assert(r.head.toLower.canFind("cache-control: public, max-age=60"), r.head);
    string etag;
    foreach (line; r.head.splitLinesCompat)
        if (line.toLower.startsWith("etag:"))
            etag = line[5 .. $].stripCompat;
    assert(etag.length, r.head);
    r = get(srv.port, "/files/hello.txt", "If-None-Match: " ~ etag ~ "\r\n");
    assert(r.status == 304, r.head);
    writeln("ok: static files with Cache-Control, ETag and 304");
}

string[] splitLinesCompat(string s)
{
    import std.string : splitLines;

    return s.splitLines;
}

string stripCompat(string s)
{
    import std.string : strip;

    return s.strip;
}

/// GET over TLS with curl (the test certificate is self-signed).
string curlGet(ushort port, string path)
{
    auto c = execute(["curl", "-sk", "--http1.1", "--max-time", "5",
            format("https://127.0.0.1:%d%s", port, path)]);
    enforce(c.status == 0, c.output);
    return c.output;
}

void testHttps()
{
    auto srv = Server.start((ref App app) {
        app.useHttps(certDir ~ "/server.crt", certDir ~ "/server.key");
        app.get("/secure", (Request req, Response res) { res.body = "tls " ~ req.httpVersion; });
    }, true);
    scope (exit)
        srv.stop();
    auto body = curlGet(srv.port, "/secure");
    assert(body == "tls HTTP/1.1", body);
    writeln("ok: HTTPS round trip");
}

// --- WebSocket client --------------------------------------------------------

ubyte[] maskedFrame(ubyte head0, const(ubyte)[] payload)
{
    static immutable ubyte[4] mask = [0x37, 0xfa, 0x21, 0x3d];
    ubyte[] f = [head0, cast(ubyte)(0x80 | payload.length)];
    f ~= mask[];
    foreach (i, b; payload)
        f ~= cast(ubyte)(b ^ mask[i % 4]);
    return f;
}

void recvExact(Socket s, ubyte[] buf)
{
    size_t got;
    while (got < buf.length)
    {
        auto n = s.receive(buf[got .. $]);
        if (n < 0 && interrupted())
            continue; // a GC pause signal interrupted the call
        enforce(n > 0, "connection closed");
        got += n;
    }
}

ubyte[] readFrame(Socket s, out ubyte head0)
{
    ubyte[2] h;
    recvExact(s, h[]);
    head0 = h[0];
    size_t len = h[1] & 0x7f;
    enforce(len < 126);
    auto p = new ubyte[len];
    recvExact(s, p);
    return p;
}

void testWebSocket()
{
    auto srv = Server.start((ref App app) {
        string prefix = "d:";
        app.ws("/ws", (WebSocket ws) {
            Frame f;
            while (ws.receive(f))
                ws.sendText(prefix ~ f.text);
        });
        app.wsDeflate("/ws", false);
        app.ws("/ws-origin", (WebSocket ws) {});
        app.wsAllowOrigins("/ws-origin", ["https://good.example"]);
    });
    scope (exit)
        srv.stop();

    auto s = new TcpSocket();
    scope (exit)
        s.close();
    s.setOption(SocketOptionLevel.SOCKET, SocketOption.RCVTIMEO, dur!"seconds"(5));
    s.connect(new InternetAddress("127.0.0.1", srv.port));
    s.send("GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n" ~
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n");
    char[] head;
    ubyte[1] c;
    while (!head.endsWith("\r\n\r\n"))
    {
        recvExact(s, c[]);
        head ~= cast(char) c[0];
    }
    assert(head.startsWith("HTTP/1.1 101"), head);
    assert(head.canFind("s3pPLMBiTxaQ9kYGzzhZRbK+xOo="), head);

    s.send(maskedFrame(0x81, cast(const(ubyte)[]) "hello"));
    ubyte h0;
    auto p = readFrame(s, h0);
    assert(h0 == 0x81 && cast(string) p == "d:hello", cast(string) p);
    s.send(maskedFrame(0x88, [0x03, 0xE8]));
    p = readFrame(s, h0);
    assert(h0 == 0x88);

    auto r = get(srv.port, "/ws-origin", "Upgrade: websocket\r\nConnection: Upgrade\r\n" ~
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n" ~
            "Origin: https://evil.example\r\n");
    assert(r.status == 403, r.head);
    writeln("ok: WebSocket echo with captured context, deflate switch, Origin allow-list");
}

void testDispatchAndOwnership()
{
    import core.memory : GC;

    shared int calls;
    {
        auto app = App.create();
        // A separate frame per closure (a loop body shares one).
        Handler make(string tag)
        {
            return (Request req, Response res) {
                atomicOp!"+="(calls, 1);
                res.body = tag;
            };
        }

        foreach (i; 0 .. 50)
            app.get("/r" ~ i.to!string, make("route" ~ i.to!string));
        GC.collect();
        foreach (i; 0 .. 50)
        {
            auto raw = app.dispatch("GET /r" ~ i.to!string ~ " HTTP/1.1\r\nHost: x\r\n\r\n");
            assert(raw.endsWith("route" ~ i.to!string), raw);
        }
    }
    GC.collect();
    assert(atomicLoad(calls) == 50);
    writeln("ok: in-memory dispatch; closures survive GC while the app lives");
}

void main()
{
    import coverage : boundCount;

    writeln("API coverage: ", boundCount, " baseline functions declared in cwist.c");
    // Shutdowns skip the drain wait in tests.
    g_cwist_drain_timeout_sec = 0;
    // Stand-alone servers write to sockets a peer may have closed; App.listen
    // ignores SIGPIPE on its own, a hand-written accept loop has to.
    import core.sys.posix.signal : SIG_IGN, SIGPIPE, signal;

    signal(SIGPIPE, SIG_IGN);
    import t_clients : testHttpsStandalone;

    testDispatchAndOwnership();
    testHttpRoutes();
    import t_http;

    testHttpMessages();
    testSseStream();
    testDeferred();
    import t_app;

    testServerModes();
    testMultiport();
    testTlsAndHttp2();
    import t_realtime;

    testWsAsync();
    testGraphql();
    testLiveMsg();
    import t_clients;

    testHttpClient();
    testHttpsStandalone(); // after apps have served TLS and stopped in this process
    testHttp3();
    testGrpc();
    testProxy();
    import t_data;

    testNukeAndSync();
    testRedis();
    testNats();
    testSqlServers();
    import t_util;

    testHtmlAndBinding();
    testJwtClaims();
    testStaticFiles();
    testWebSocket();
    testHttps();
    writeln("all D socket tests passed");
}
