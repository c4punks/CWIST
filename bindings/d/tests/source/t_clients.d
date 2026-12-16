/**
 * Work package 4 over real sockets: the HTTP and HTTP/3 clients against the
 * binding's own servers, stand-alone TLS and HTTP/3 servers, gRPC (client
 * and channel against an app), and the reverse proxy.
 */
module t_clients;

import app;
import cwist;
import t_app : curl;

import core.atomic : atomicLoad, atomicOp, atomicStore;
import core.thread : Thread;
import core.time : MonoTime, dur;
import std.algorithm : canFind, startsWith;
import std.conv : to;
import std.file : exists, mkdirRecurse, tempDir, write;
import std.format : format;
import std.path : buildPath;
import std.process : execute;
import std.socket;
import std.stdio : writeln;

string text(const(ubyte)[] b)
{
    return cast(string) b.idup;
}

/// A certificate for localhost and 127.0.0.1 (subjectAltName), usable as its own CA bundle.
string[2] testCert()
{
    auto dir = buildPath(tempDir, "cwist-d-tests");
    mkdirRecurse(dir);
    auto crt = buildPath(dir, "san.crt"), key = buildPath(dir, "san.key");
    auto r = execute(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1",
            "-nodes", "-keyout", key, "-out", crt, "-days", "2", "-subj", "/CN=localhost", "-addext",
            "subjectAltName=DNS:localhost,IP:127.0.0.1"]);
    assert(r.status == 0, r.output);
    return [crt, key];
}

void testHttpClient()
{
    auto cert = testCert();
    {
        auto srv = Server.start((ref App app) {
            app.post("/echo", (Request req, Response res) {
                res.header("X-Seen", req.header("X-Token"));
                res.send(201, "application/octet-stream", req.body);
            });
            app.get("/moved", (Request req, Response res) { res.status = 302; res.header("Location", "/ping"); });
        });
        scope (exit)
            srv.stop();
        auto c = HttpClient.create();
        c.timeout(5000);
        const base = format("http://127.0.0.1:%d", srv.port);
        auto pong = c.get(base ~ "/ping");
        assert(pong.status == 200 && text(pong.body) == "pong");
        auto echo = c.post(base ~ "/echo", "a\0b", [ClientHeader("X-Token", "t1")]);
        assert(echo.status == 201 && text(echo.body) == "a\0b" && echo.header("X-Seen") == "t1");
        assert(c.request(Method.delete_, base ~ "/ping").status == 405 || c.request(Method.delete_, base ~ "/ping")
                .status == 404);
        assert(text(c.get(base ~ "/moved").body) == "pong"); // followed
        c.followRedirects(false);
        auto moved = c.get(base ~ "/moved");
        assert(moved.status == 302 && moved.header("Location") == "/ping");

        // file:// only below the configured root.
        auto dir = buildPath(tempDir, "cwist-d-tests", "files");
        mkdirRecurse(dir);
        write(buildPath(dir, "note.txt"), "from disk");
        bool refused;
        try
            c.get("file://" ~ buildPath(dir, "note.txt"));
        catch (CwistException)
            refused = true;
        assert(refused, "file URLs are off by default");
        c.fileRoot(dir);
        assert(text(c.get("file://" ~ buildPath(dir, "note.txt")).body) == "from disk");
        refused = false;
        try
            c.get("file://" ~ cert[0]);
        catch (CwistException)
            refused = true;
        assert(refused, "outside the file root");
    }
    {
        // TLS with verification against our own CA bundle; Alt-Svc cache on.
        auto srv = Server.start((ref App app) {
            app.useHttps(cert[0], cert[1]);
            app.useHttps2();
            app.get("/v", (Request req, Response res) { res.body = req.httpVersion; });
        }, true);
        scope (exit)
            srv.stop();
        auto c = HttpClient.create();
        c.caBundle(cert[0]).altSvc(true).altSvcDb(buildPath(tempDir, "cwist-d-tests", "altsvc.txt"));
        auto v = c.get(format("https://localhost:%d/v", srv.port));
        assert(v.status == 200 && text(v.body).canFind("2"), text(v.body));
        auto strict = HttpClient.create();
        bool rejected;
        try
            strict.get(format("https://localhost:%d/v", srv.port)); // system store does not know the test CA
        catch (CwistException)
            rejected = true;
        assert(rejected);
    }
    writeln("ok: HttpClient (GET, POST with headers and binary body, redirects, file root, TLS with a CA bundle)");
}

/**
 * Runs first in the process: once an App has served TLS and stopped, CWIST
 * keeps its HTTPS pool marked as shut down and cwist_https_send_response
 * refuses to write on stand-alone connections.
 */
void testHttpsStandalone()
{
    import core.sys.posix.sys.socket : accept;
    import core.sys.posix.unistd : close;

    auto cert = testCert();
    auto listener = new TcpSocket();
    listener.setOption(SocketOptionLevel.SOCKET, SocketOption.REUSEADDR, true);
    listener.bind(new InternetAddress("127.0.0.1", 0));
    listener.listen(8);
    const port = (cast(InternetAddress) listener.localAddress).port;
    const before = tlsStats();

    shared int pushCalls, h1Requests;
    auto h1 = HttpsContext.create(cert[0], cert[1]);
    auto h2 = HttpsContext.create(cert[0], cert[1], true);
    h2.reload(cert[0], cert[1]);
    bool reloadFailed;
    try
        h2.reload("/nonexistent.crt", "/nonexistent.key");
    catch (CwistException)
        reloadFailed = true;
    assert(reloadFailed);

    // Connections 1 and 2 use the HTTP/1.1 context, 3 the HTTP/2 one, 4 fails its handshake.
    auto server = new Thread({
        foreach (n; 0 .. 4)
        {
            const fd = accept(listener.handle, null, null);
            assert(fd >= 0);
            HttpsConnection conn;
            try
                conn = HttpsConnection.accept(n == 2 ? h2 : h1, fd);
            catch (CwistException)
            {
                close(fd); // a failed handshake leaves the socket with the caller
                continue;
            }
            if (conn.usesHttp2)
            {
                assert(conn.protocol == HttpsProtocol.http2);
                conn.serveHttp2((Request req, Response res) {
                    if (req.path == "/boom")
                        throw new Exception("handler failed");
                    pushHttp2(req, "/style.css", "text/css", "body{}");
                    atomicOp!"+="(pushCalls, 1);
                    res.body = "h2 " ~ req.path;
                });
                conn.close();
                continue;
            }
            assert(conn.protocol == HttpsProtocol.http11);
            OwnedRequest req;
            while (conn.receive(req))
            {
                atomicOp!"+="(h1Requests, 1);
                auto res = OwnedResponse.create();
                res.send(200, "text/plain", "h1 " ~ req.path);
                if (req.method == Method.head)
                    conn.sendHead(res);
                else
                    conn.send(res);
                if (req.header("Connection") == "close")
                    break;
                conn.idle;
            }
            conn.close();
            conn.close();
            bool closed;
            try
                conn.idle;
            catch (CwistException)
                closed = true;
            assert(closed);
        }
    });
    server.start();

    const url = format("https://localhost:%d", port);
    auto get1 = curl("--http1.1", "--cacert", cert[0], "-H", "Connection: close", url ~ "/one");
    assert(get1 == "h1 /one", get1);
    auto head = curl("--http1.1", "--cacert", cert[0], "-I", "-H", "Connection: close", url ~ "/two");
    assert(head.startsWith("HTTP/1.1 200"), head);
    {
        auto c = HttpClient.create();
        c.caBundle(cert[0]);
        auto r = c.get(url ~ "/three");
        assert(text(r.body) == "h2 /three", text(r.body));
        assert(c.get(url ~ "/boom").status == 500);
    }
    // A client that does not speak TLS: the handshake fails and accept throws.
    {
        auto plain = new TcpSocket();
        plain.connect(new InternetAddress("127.0.0.1", port));
        plain.send("GET / HTTP/1.1\r\n\r\n");
        plain.close();
    }
    server.join();
    listener.close();
    const after = tlsStats();
    assert(after.handshakes >= before.handshakes + 3, format("%s -> %s", before, after));
    assert(after.tls13 > before.tls13);
    assert(atomicLoad(h1Requests) == 2 && atomicLoad(pushCalls) == 1);
    h1.close();
    h2.close();
    writeln("ok: stand-alone TLS (HttpsContext, HttpsConnection over HTTP/1.1 and HTTP/2, reload, counters)");
}

void testHttp3()
{
    auto udp = new UdpSocket();
    udp.bind(new InternetAddress("127.0.0.1", 0));
    const port = (cast(InternetAddress) udp.localAddress).port;

    shared int datagrams;
    auto server = Http3Server.createEphemeral();
    server.datagrams(true).push(true).idleTimeout(5000).onDatagram((Http3Peer peer, const(ubyte)[] data) {
        atomicOp!"+="(datagrams, 1);
        if (data == cast(const(ubyte)[]) "throw")
            throw new Exception("datagram handler failed");
        peer.send(cast(const(ubyte)[]) "echo:" ~ data);
    });
    auto runner = new Thread({
        server.serve(udp.handle, (Request req, Response res) {
            if (req.path == "/boom")
                throw new Exception("handler failed");
            if (req.path == "/push")
                pushHttp3(req, "/pushed.css", "text/css");
            res.header("X-Proto", req.httpVersion);
            res.send(200, "text/plain", "h3 " ~ req.path ~ " " ~ text(req.body));
        });
    });
    runner.start();
    // A failed check must not leave the server thread running: the process would never exit.
    scope (failure)
    {
        server.stop();
        runner.join();
    }
    foreach (i; 0 .. 200)
    {
        if (server.running)
            break;
        Thread.sleep(dur!"msecs"(10));
    }
    assert(server.running);

    {
        // Verification is on by default: the self-signed certificate is refused.
        auto strict = Http3Client.create("127.0.0.1", port);
        strict.timeout(3000).connectTimeout(3000);
        bool refused;
        try
            strict.get("/");
        catch (CwistException)
            refused = true;
        assert(refused);
    }
    {
        auto c = Http3Client.create("127.0.0.1", port);
        c.insecure(true).timeout(5000).connectTimeout(5000).datagrams(true);
        auto r = c.get("/hello");
        assert(r.status == 200 && text(r.body) == "h3 /hello ", text(r.body));
        auto p = c.request(Method.post, "/submit", "payload", [ClientHeader("x-test", "1")]);
        assert(text(p.body) == "h3 /submit payload", text(p.body));
        assert(c.get("/boom").status == 500);
        assert(c.get("/push").status == 200);
        // The mode cannot change on a live connection.
        bool busy;
        try
            c.datagrams(false);
        catch (CwistException)
            busy = true;
        assert(busy);

        // Datagrams in both directions; a failing server callback drops only its datagram.
        c.sendDatagram("throw");
        ubyte[] echo;
        bool got;
        // poll() returns as soon as there is something to do, so bound the wait by time.
        const until = MonoTime.currTime + dur!"seconds"(10);
        while (MonoTime.currTime < until)
        {
            c.sendDatagram("ping");
            c.poll(20);
            if (c.recvDatagram(echo))
            {
                got = true;
                break;
            }
        }
        assert(got && text(echo) == "echo:ping", text(echo));
        assert(c.datagramStats.enqueued >= 1 && c.datagramStats.dequeued >= 1);
        assert(atomicLoad(datagrams) >= 2);
    }
    server.stop();
    runner.join();
    server.lastCloseError(); // only that it can be read after the loop
    server.close();
    udp.close();

    // HTTP/3 next to HTTP/1.1 on an App.
    shared int appDatagrams;
    auto srv = Server.start((ref App app) {
        app.useHttp3();
        app.http3Datagrams(true).http3Push(true).http3EarlyData(false).http3EarlyDataGuard(true)
            .http3IdleTimeout(5000).http3HandshakeTimeout(5000).http3PingPeriod(0).http3NoProgressTimeout(0)
            .http3OnDatagram((Http3Peer peer, const(ubyte)[] data) {
                atomicOp!"+="(appDatagrams, 1);
                peer.send(cast(const(ubyte)[]) "app-echo:" ~ data);
            });
        app.get("/v", (Request req, Response res) { res.body = "app " ~ req.httpVersion; });
        app.get("/dg", (Request req, Response res) {
            // The QUIC connection of this request, and a push on its stream.
            auto peer = http3Peer(req);
            const sent = peer.valid && peer.send("from handler");
            const pushed = pushHttp3(req, "/pushed.css", "text/css");
            res.body = (peer.valid ? "peer" : "nopeer") ~ (sent ? " sent" : " unsent") ~ (pushed ? " pushed" : " unpushed");
        });
    });
    scope (exit)
        srv.stop();
    auto c = Http3Client.create("127.0.0.1", srv.port);
    c.insecure(true).timeout(5000).connectTimeout(5000).datagrams(true);
    auto v = c.get("/v");
    assert(v.status == 200 && text(v.body).startsWith("app HTTP/3"), text(v.body));
    // Over HTTP/1.1 the same route has no QUIC peer and cannot push.
    assert(get(srv.port, "/dg").body == "nopeer unsent unpushed");
    auto dg = text(c.get("/dg").body);
    assert(dg.startsWith("peer sent"), dg);
    ubyte[] fromHandler;
    bool arrived;
    auto until = MonoTime.currTime + dur!"seconds"(10);
    while (MonoTime.currTime < until)
    {
        c.poll(20);
        if (c.recvDatagram(fromHandler))
        {
            arrived = true;
            break;
        }
    }
    assert(arrived && text(fromHandler) == "from handler", text(fromHandler));
    ubyte[] appEcho;
    arrived = false;
    until = MonoTime.currTime + dur!"seconds"(10);
    while (MonoTime.currTime < until)
    {
        c.sendDatagram("hi");
        c.poll(20);
        if (c.recvDatagram(appEcho))
        {
            arrived = true;
            break;
        }
    }
    assert(arrived && text(appEcho) == "app-echo:hi" && atomicLoad(appDatagrams) >= 1, text(appEcho));
    writeln("ok: HTTP/3 (Http3Server and App.useHttp3 against Http3Client, datagrams both ways, from a handler too)");
}

void testGrpc()
{
    shared int flaky, blocked, entered;
    auto srv = Server.start((ref App app) {
        app.useHttp2();
        app.grpcUnary("t.Svc", "Echo", (Request req, const(ubyte)[] msg) {
            return cast(const(ubyte)[])(grpcMetadata(req, "te") ~ ":") ~ msg;
        });
        app.grpcUnary("t.Svc", "Fail", delegate const(ubyte)[](Request req, const(ubyte)[] msg) {
            throw new GrpcException(GrpcStatus.permissionDenied, "not for you");
        });
        app.grpcUnary("t.Svc", "Flaky", delegate const(ubyte)[](Request req, const(ubyte)[] msg) {
            if (atomicOp!"+="(flaky, 1) == 1)
                throw new GrpcException(GrpcStatus.unavailable, "try again");
            return cast(const(ubyte)[]) "second try";
        });
        app.grpcStream("t.Svc", "Lots", (GrpcStream s) {
            const(ubyte)[] msg;
            assert(s.recv(msg));
            const n = msg[0];
            assert(!s.recv(msg));
            assert(s.deadlineRemainingMs > 0 && !s.cancelled && !s.closed);
            assert(s.request.path == "/t.Svc/Lots");
            foreach (ubyte i; 0 .. n)
                if (!s.send([i]))
                    break; // the client went away
            s.retryPushback(-1);
            s.close(GrpcStatus.ok, "done");
        });
        app.grpcStream("t.Svc", "Block", (GrpcStream s) {
            atomicOp!"+="(entered, 1);
            scope (exit)
                atomicOp!"+="(blocked, 1);
            const(ubyte)[] msg;
            while (s.recv(msg))
            {
            }
            // Wait for the deadline: recv then throws and the call ends with that status.
            foreach (i; 0 .. 500)
            {
                if (s.cancelled)
                    break;
                Thread.sleep(dur!"msecs"(10));
            }
            s.recv(msg);
        });
        app.grpcStream("t.Svc", "Throw", (GrpcStream s) { throw new Exception("bug"); });
        app.grpcUnary("t.Svc", "Gone", (Request req, const(ubyte)[] msg) => msg);
        assert(app.grpcUnregister("t.Svc", "Gone"));
        app.grpcHealth().grpcReflection();
        app.grpcHealthStatus("t.Svc", true);
    });
    scope (exit)
        srv.stop();

    {
        auto c = GrpcClient.connect("127.0.0.1", srv.port);
        assert(!c.dead);
        auto echo = c.unary("/t.Svc/Echo", "hi", 5000);
        assert(echo.ok && text(echo.response) == "trailers:hi", text(echo.response));
        auto fail = c.unary("/t.Svc/Fail", "x", 5000);
        assert(fail.status == GrpcStatus.permissionDenied && fail.message == "not for you" && fail.response is null);
        auto missing = c.unary("/t.Svc/Missing", "x", 5000);
        assert(!missing.ok && missing.message.canFind("404"), format("%s %s", missing.status, missing.message));
        auto gone = c.unary("/t.Svc/Gone", "x", 5000);
        assert(gone.status == GrpcStatus.unimplemented, format("%s %s", gone.status, gone.message));
        auto thrown = c.unary("/t.Svc/Throw", "x", 5000);
        assert(thrown.status == GrpcStatus.internal, format("%s %s", thrown.status, thrown.message));
        {
            auto call = c.call("/t.Svc/Lots", [ubyte(5)], 5000, 1);
            // One call at a time on a client.
            bool second;
            try
                auto other = c.call("/t.Svc/Echo", "x");
            catch (CwistException)
                second = true;
            assert(second);
            assert(call.awaitHeaders() && call.committed && !call.refused);
            const(ubyte)[] msg;
            ubyte[] seen;
            while (call.recv(msg))
                seen ~= msg[0];
            assert(seen == [0, 1, 2, 3, 4]);
            auto fin = call.finish();
            assert(fin.ok && fin.message == "done", fin.message);
            assert(call.status == GrpcStatus.ok);
            int pushback;
            assert(call.retryPushback(pushback) && pushback < 0);
            call.close();
            call.close();
            bool closed;
            try
                call.finish();
            catch (CwistException)
                closed = true;
            assert(closed);
        }
        {
            auto call = c.call("/t.Svc/Block", "x", 300);
            assert(call.finish().status == GrpcStatus.deadlineExceeded);
        }
        {
            auto call = c.call("/t.Svc/Block", "x", 5000);
            // Cancelled and closed at once, the call may never reach the server.
            const until = MonoTime.currTime + dur!"seconds"(4);
            while (atomicLoad(entered) < 2 && MonoTime.currTime < until)
                Thread.sleep(dur!"msecs"(5));
            assert(atomicLoad(entered) == 2, "the second call must have reached its handler");
            call.cancel();
            assert(call.finish().status == GrpcStatus.cancelled);
        }
    }
    {
        auto opts = GrpcChannelOptions(null, false, true, 2000, GrpcLbPolicy.roundRobin,
                GrpcRetryPolicy(3, 10, 50, 2.0, [GrpcStatus.unavailable]), GrpcRetryThrottle(10, 0.5));
        auto ch = GrpcChannel.connect(format("ipv4:127.0.0.1:%d", srv.port), opts);
        auto echo = ch.unary("/t.Svc/Echo", "ch", 5000);
        assert(echo.ok && text(echo.response) == "trailers:ch", echo.message);
        assert(ch.state == GrpcChannelState.ready);
        {
            auto call = ch.call("/t.Svc/Flaky", "x", 5000);
            const(ubyte)[] msg;
            assert(call.recv(msg) && text(msg) == "second try");
            assert(call.finish().ok && call.attempts == 2);
        }
        {
            auto call = ch.call("/t.Svc/Lots", [ubyte(3)], 5000);
            const(ubyte)[] msg;
            size_t n;
            while (call.recv(msg))
                n++;
            assert(n == 3 && call.finish().ok);
        }
        auto fail = ch.unary("/t.Svc/Fail", "x", 5000);
        assert(fail.status == GrpcStatus.permissionDenied && fail.message == "not for you",
                format("%s [%s]", fail.status, fail.message));
        // The standard health service, with a protobuf request and reply.
        PbWriter w;
        w.text(1, "t.Svc");
        auto health = ch.unary("/grpc.health.v1.Health/Check", w.data, 5000);
        assert(health.ok);
        auto r = PbReader(health.response);
        PbField f;
        assert(r.next(f) && f.number == 1 && f.varint == 1); // SERVING
        ch.applyServiceConfig(`{"methodConfig":[{"name":[{"service":"t.Svc"}],"timeout":"2s"}]}`);
        {
            // A channel call is committed when it is returned; cancel it mid-stream. Last on this
            // channel: the call after a mid-stream cancel was seen to fail once with UNAVAILABLE.
            auto call = ch.call("/t.Svc/Lots", [ubyte(200)], 5000);
            const(ubyte)[] msg;
            assert(call.recv(msg));
            call.cancel();
            assert(call.finish().status == GrpcStatus.cancelled);
        }
    }
    foreach (i; 0 .. 1500)
    {
        if (atomicLoad(blocked) == 2)
            break;
        Thread.sleep(dur!"msecs"(10));
    }
    assert(atomicLoad(blocked) == 2, format("%d of 2 blocked handlers have unwound", atomicLoad(blocked)));
    writeln("ok: gRPC (unary, streaming, deadline, cancel, retry policy, health) with GrpcClient and GrpcChannel");
}

/// A tiny HTTP/1.1 upstream that reports the request line and Host it saw.
Thread startUpstream(TcpSocket listener, shared(bool)* stop)
{
    auto t = new Thread({
        auto ready = new SocketSet();
        while (!atomicLoad(*stop))
        {
            // A receive timeout does not end accept() on macOS, so wait with select().
            ready.reset();
            ready.add(listener);
            if (Socket.select(ready, null, null, dur!"msecs"(100)) <= 0)
                continue;
            Socket c;
            try
                c = listener.accept();
            catch (SocketException)
                continue;
            c.setOption(SocketOptionLevel.SOCKET, SocketOption.RCVTIMEO, dur!"seconds"(2));
            char[] head;
            char[1024] buf;
            while (!head.canFind("\r\n\r\n"))
            {
                auto n = c.receive(buf[]);
                if (n < 0 && interrupted())
                    continue;
                if (n <= 0)
                    break;
                head ~= buf[0 .. n];
            }
            import std.string : indexOf, splitLines;

            auto lines = head.idup.splitLines;
            string host;
            foreach (l; lines)
                if (l.length > 5 && l[0 .. 5] == "Host:")
                    host = l[5 .. $];
            auto body_ = (lines.length ? lines[0] : "") ~ "|" ~ host;
            c.send("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nConnection: close\r\nContent-Length: " ~ body_.length
                .to!string ~ "\r\n\r\n" ~ body_);
            c.close();
        }
    });
    t.start();
    return t;
}

void testProxy()
{
    auto upstream = new TcpSocket();
    upstream.setOption(SocketOptionLevel.SOCKET, SocketOption.REUSEADDR, true);
    upstream.bind(new InternetAddress("127.0.0.1", 0));
    upstream.listen(16);
    const up = (cast(InternetAddress) upstream.localAddress).port;
    shared bool stop;
    auto upThread = startUpstream(upstream, &stop);

    auto udpEcho = new UdpSocket();
    udpEcho.bind(new InternetAddress("127.0.0.1", 0));
    udpEcho.setOption(SocketOptionLevel.SOCKET, SocketOption.RCVTIMEO, dur!"msecs"(100));
    const udpUp = (cast(InternetAddress) udpEcho.localAddress).port;
    auto udpThread = new Thread({
        ubyte[512] buf;
        while (!atomicLoad(stop))
        {
            Address from;
            auto n = udpEcho.receiveFrom(buf[], from);
            if (n > 0)
                udpEcho.sendTo(cast(const(ubyte)[]) "udp:" ~ buf[0 .. n], from);
        }
    });
    udpThread.start();

    const fwd = freePort(), named = freePort(), tcp = freePort(), udp = freePort();
    proxyReset();
    proxyConfigure(ProxyConfig(false, false, false, null, null, false, 2000, 5000));
    proxyPortForward(fwd, up);
    proxyRoute(format("http://localhost:%d", named), "/api", format("http://127.0.0.1:%d", up), "/v1");
    proxyTcpForward(tcp, "127.0.0.1", up);
    proxyUdpForward(udp, "127.0.0.1", udpUp);
    auto proxy = new Thread({ proxyListen(); });
    proxy.start();

    Reply r;
    foreach (attempt; 0 .. 200)
    {
        try
        {
            r = get(fwd, "/a?x=1");
            if (r.status == 200)
                break;
        }
        catch (Exception)
        {
        }
        Thread.sleep(dur!"msecs"(25));
    }
    assert(r.status == 200 && r.body.startsWith("GET /a?x=1 HTTP/1.1|"), r.body);

    // A named origin serves only its own Host, and rewrites the route prefix.
    auto viaName = parse(rawRequest(named, format(
            "GET /api/users?q=1 HTTP/1.1\r\nHost: localhost:%d\r\nConnection: close\r\n\r\n", named)));
    assert(viaName.status == 200 && viaName.body.startsWith("GET /v1/users?q=1 HTTP/1.1|"), viaName.body);
    assert(viaName.body.canFind(format("127.0.0.1:%d", up)), viaName.body); // Host not preserved
    assert(parse(rawRequest(named, format(
            "GET /api/users HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nConnection: close\r\n\r\n", named))).status == 421);
    assert(parse(rawRequest(named, format(
            "GET /other HTTP/1.1\r\nHost: localhost:%d\r\nConnection: close\r\n\r\n", named))).status == 404);

    // Raw TCP relay: bytes pass through untouched.
    auto viaTcp = get(tcp, "/raw");
    assert(viaTcp.status == 200 && viaTcp.body.startsWith("GET /raw HTTP/1.1|"), viaTcp.body);

    // UDP relay keeps datagram boundaries.
    auto client = new UdpSocket();
    client.setOption(SocketOptionLevel.SOCKET, SocketOption.RCVTIMEO, dur!"seconds"(1));
    ubyte[64] buf;
    ptrdiff_t n = -1;
    foreach (attempt; 0 .. 5)
    {
        client.sendTo("dgram", new InternetAddress("127.0.0.1", udp));
        n = client.receive(buf[]);
        if (n > 0)
            break;
    }
    assert(n > 0 && text(buf[0 .. n]) == "udp:dgram");
    client.close();

    // Rules are frozen while the proxy serves.
    bool frozen;
    try
        proxyPortForward(freePort(), up);
    catch (CwistException)
        frozen = true;
    assert(frozen);

    shutdown();
    proxy.join();
    atomicStore(stop, true);
    upThread.join();
    udpThread.join();
    upstream.close();
    udpEcho.close();
    proxyReset();
    writeln("ok: reverse proxy (port forward, named origin with route rewrite, TCP and UDP relays)");
}
