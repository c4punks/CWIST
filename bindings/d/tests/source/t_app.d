/**
 * Work package 2 over real sockets: server modes, multiport, rate limiting
 * by peer address, raw WebSocket handlers, TLS reload, HTTP/2, Swagger.
 */
module t_app;

import app;
import cwist;

import core.thread : Thread;
import core.time : dur;
import std.algorithm : canFind, startsWith;
import std.conv : to;
import std.file : write;
import std.format : format;
import std.path : buildPath;
import std.process : environment, execute;
import std.stdio : writeln;
import std.string : strip, toLower;

extern (C) void rawWs(cwist_websocket* ws)
{
    // Echo one message through the wrapper types.
    auto sock = WebSocket(ws);
    try
    {
        Frame f;
        if (sock.receive(f))
            sock.sendText("raw:" ~ f.text);
    }
    catch (Exception)
    {
    }
}

string wsRoundTrip(ushort port, string path, string message)
{
    import std.socket : InternetAddress, SocketOption, SocketOptionLevel, TcpSocket;

    auto s = new TcpSocket();
    scope (exit)
        s.close();
    s.setOption(SocketOptionLevel.SOCKET, SocketOption.RCVTIMEO, dur!"seconds"(5));
    s.connect(new InternetAddress("127.0.0.1", port));
    s.send("GET " ~ path ~ " HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n" ~
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n");
    char[] head;
    ubyte[1] c;
    while (!head.canFind("\r\n\r\n"))
    {
        recvExact(s, c[]);
        head ~= cast(char) c[0];
    }
    assert(head.startsWith("HTTP/1.1 101"), head);
    s.send(maskedFrame(0x81, cast(const(ubyte)[]) message));
    ubyte h0;
    auto p = readFrame(s, h0);
    return cast(string) p;
}

void testServerModes()
{
    void routes(ref App app)
    {
        app.use(accessLogMiddleware(AccessLogFormat.json));
        app.use(rateLimitMiddleware(20));
        app.get("/mode", (Request req, Response res) { res.body = "served"; });
        app.wsRaw("/raw", &rawWs);
        app.wsRaw("/raw-opt", &rawWs, CWIST_ENDPOINT_DEFAULT);
        auto spec = buildPath(environment.get("TMPDIR", "."), "cwist-d-openapi.json");
        write(spec, `{"openapi":"3.1.0","info":{"title":"t","version":"1"},"paths":{}}`);
        app.enableSwagger("/docs", spec);
    }

    // Classic thread pool instead of the reactor.
    {
        rateLimitReset();
        auto srv = Server.start(&routes, false, (ref App app, ushort port) { app.listen(port, 1, 0); });
        scope (exit)
            srv.stop();
        assert(get(srv.port, "/mode").body == "served");
        assert(wsRoundTrip(srv.port, "/raw", "a") == "raw:a");
        assert(wsRoundTrip(srv.port, "/raw-opt", "b") == "raw:b");
        auto docs = get(srv.port, "/docs");
        assert(docs.status == 200 && docs.body.toLower.canFind("swagger"), docs.head);
        // The peer address is known on a socket: the per-IP limit applies.
        int limited;
        foreach (i; 0 .. 30)
            if (get(srv.port, "/mode").status == 429)
                limited++;
        assert(limited >= 1, "rate limit never answered 429");
        rateLimitReset();
    }
    // Worker count and mode from the environment.
    {
        environment["CWIST_WORKERS"] = "1";
        environment["CWIST_C1M_MODE"] = "1";
        installShutdownHandlers();
        restoreShutdownHandlers();
        drainTimeout(0);
        auto srv = Server.start(&routes, false, (ref App app, ushort port) { app.listenEnv(port); });
        scope (exit)
            srv.stop();
        assert(get(srv.port, "/mode").body == "served");
        rateLimitReset();
    }
    writeln("ok: classic and environment-driven listen, rate limit by peer, raw WebSocket handlers, Swagger");
}

void testMultiport()
{
    const extra = freePort();
    auto srv = Server.start((ref App app) {
        app.get("/who", (Request req, Response res) { res.body = "root"; });
    }, false, (ref App app, ushort port) {
        auto sub = app.portApp(port, extra);
        sub.get("/who", (Request req, Response res) { res.body = "sub"; });
        sub.get("/ping", (Request req, Response res) { res.body = "pong"; });
        bool refused;
        try
            app.portApp(port, port);
        catch (CwistException)
            refused = true;
        assert(refused, "the public port has no sub-app");
        app.listenMultiport(port, [extra]);
    });
    scope (exit)
        srv.stop();
    assert(get(srv.port, "/who").body == "root");
    assert(get(extra, "/who").body == "sub");
    writeln("ok: multiport with a per-port sub-app");
}

string curl(string[] args...)
{
    auto c = execute(["curl", "-sSk", "--max-time", "5"] ~ args);
    assert(c.status == 0, format("curl exit %d: %s", c.status, c.output));
    return c.output;
}

void testTlsAndHttp2()
{
    // h2c with prior knowledge.
    {
        auto srv = Server.start((ref App app) {
            app.useHttp2();
            app.get("/v", (Request req, Response res) { res.body = "h2c " ~ req.httpVersion; });
        });
        scope (exit)
            srv.stop();
        auto out_ = curl("--http2-prior-knowledge", "-w", " %{http_version}", format("http://127.0.0.1:%d/v", srv.port));
        assert(out_.startsWith("h2c") && out_.strip.canFind(" 2"), out_);
    }
    // HTTP/2 over TLS, PQC groups, TLS groups override and certificate reload.
    {
        shared App* live;
        auto srv = Server.start((ref App app) {
            app.useHttps(certDir ~ "/server.crt", certDir ~ "/server.key");
            app.useHttps2().usePqc(true).tlsGroups("X25519MLKEM768:X25519:P-256");
            app.tlsGroups(null);
            app.get("/v", (Request req, Response res) { res.body = "tls " ~ req.httpVersion; });
            app.get("/reload", (Request req, Response res) {
                // Safe from any thread while serving; a bad path keeps the old certificate.
                bool failed;
                try
                    app.reloadTls("/nonexistent/cert.pem", "/nonexistent/key.pem");
                catch (CwistException)
                    failed = true;
                app.reloadTls(certDir ~ "/server.crt", certDir ~ "/server.key");
                res.body = failed ? "reloaded" : "bad reload accepted";
            });
        }, true);
        scope (exit)
            srv.stop();
        auto out_ = curl("--http2", "-w", " %{http_version}", format("https://127.0.0.1:%d/v", srv.port));
        assert(out_.startsWith("tls") && out_.strip.canFind(" 2"), out_);
        assert(curl("--http1.1", format("https://127.0.0.1:%d/reload", srv.port)) == "reloaded");
        assert(curl("--http1.1", format("https://127.0.0.1:%d/v", srv.port)) == "tls HTTP/1.1");
    }
    writeln("ok: h2c, HTTP/2 over TLS, PQC and TLS groups, certificate reload");
}
