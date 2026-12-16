/**
 * Work package 1 over real sockets: cookies, multipart, client address,
 * streamed and zero-copy bodies, file bodies, Server-Sent Events in both
 * modes, and deferred responses.
 */
module t_http;

import app;
import cwist;

import core.atomic : atomicLoad, atomicOp, atomicStore;
import core.thread : Thread;
import core.time : dur;
import std.algorithm : canFind, startsWith;
import std.conv : to;
import std.stdio : writeln;
import std.string : toLower;

void testHttpMessages()
{
    auto srv = Server.start((ref App app) {
        app.get("/cookies", (Request req, Response res) {
            res.setCookie("seen", req.cookie("sid"), CookieOptions("/", null, 30, true));
            res.deleteCookie("old");
            res.body = "sid=" ~ req.cookie("sid");
        });
        app.post("/upload", (Request req, Response res) {
            auto mp = req.multipart();
            string out_;
            foreach (f; mp)
                out_ ~= f.name.idup ~ "(" ~ f.filename.idup ~ ")=" ~ f.data.length.to!string ~ ";";
            res.body = out_;
        });
        app.get("/ip", (Request req, Response res) { res.body = req.clientIp; });
        app.get("/stream", (Request req, Response res) {
            res.header("Content-Type", "text/plain");
            res.streamBegin();
            foreach (i; 0 .. 3)
                res.streamWrite("chunk" ~ i.to!string ~ "\n");
            res.streamEnd();
        });
        app.get("/pinned", (Request req, Response res) {
            // Unreferenced after the call: only the pin keeps it alive.
            res.bodyPinned(("pinned-" ~ req.queryParam("v")).idup);
        });
        app.get("/file", (Request req, Response res) { res.sendFile(__FILE_FULL_PATH__, "text/x-d"); });
        app.get("/events", (Request req, Response res) {
            res.sseInit();
            res.sseEvent(SseEvent("one", "tick", "1"));
            res.sseComment("done");
        });
        app.get("/params", (Request req, Response res) {
            string out_;
            foreach (k, v; req.queryParams)
                out_ ~= k.idup ~ "=" ~ v.idup ~ ";";
            res.body = out_;
        });
    });
    scope (exit)
        srv.stop();

    auto r = get(srv.port, "/cookies", "Cookie: sid=abc; other=1\r\n");
    assert(r.status == 200 && r.body == "sid=abc", r.body);
    assert(r.head.canFind("seen=abc") && r.head.canFind("Max-Age=30") && r.head.canFind("old="), r.head);

    enum form = "--B\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\n1\r\n"
        ~ "--B\r\nContent-Disposition: form-data; name=\"f\"; filename=\"x.bin\"\r\n\r\n\x00\x01\x02\x03\r\n--B--\r\n";
    r = parse(rawRequest(srv.port, "POST /upload HTTP/1.1\r\nHost: x\r\nContent-Type: multipart/form-data; boundary=B\r\n"
            ~ "Content-Length: " ~ form.length.to!string ~ "\r\nConnection: close\r\n\r\n" ~ form));
    assert(r.status == 200 && r.body == "a()=1;f(x.bin)=4;", r.body);
    // Not multipart: the handler throws, the trampoline answers 500.
    r = parse(rawRequest(srv.port, "POST /upload HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\nConnection: close\r\n\r\nx"));
    assert(r.status == 500, r.head);

    assert(get(srv.port, "/ip").body == "127.0.0.1");

    r = get(srv.port, "/stream");
    assert(r.status == 200 && r.head.toLower.canFind("transfer-encoding: chunked"), r.head);
    assert(r.body == "7\r\nchunk0\n\r\n7\r\nchunk1\n\r\n7\r\nchunk2\n\r\n0\r\n\r\n", r.body);

    foreach (i; 0 .. 20)
    {
        import core.memory : GC;

        r = get(srv.port, "/pinned?v=" ~ i.to!string);
        assert(r.body == "pinned-" ~ i.to!string, r.body);
        GC.collect();
    }

    r = get(srv.port, "/file");
    assert(r.status == 200 && r.body.startsWith("/**") && r.head.toLower.canFind("content-type: text/x-d"), r.head);

    r = get(srv.port, "/events");
    assert(r.head.toLower.canFind("content-type: text/event-stream"), r.head);
    assert(r.body == "id: 1\nevent: tick\ndata: one\n\n: done\n\n", r.body);

    r = get(srv.port, "/params?b=2");
    assert(r.body == "b=2;", r.body);
    writeln("ok: cookies, multipart, client address, streamed/pinned/file bodies, SSE response mode");
}

void testSseStream()
{
    shared int closedSends;
    auto srv = Server.start((ref App app) {
        app.get("/live", (Request req, Response res) {
            auto stream = req.sseOpen();
            // The stream owns the socket and outlives the handler.
            new Thread({
                try
                {
                    stream.send(SseEvent("first", "greeting"));
                    stream.send("count", "7", 250, "second");
                    stream.comment("bye");
                }
                catch (Exception)
                {
                }
                stream.close();
                stream.close(); // idempotent
                try
                    stream.comment("after close");
                catch (CwistException)
                    atomicOp!"+="(closedSends, 1);
            }).start();
        });
    });
    scope (exit)
        srv.stop();
    auto raw = rawRequest(srv.port, "GET /live HTTP/1.1\r\nHost: x\r\n\r\n");
    assert(raw.startsWith("HTTP/1.1 200"), raw);
    assert(raw.toLower.canFind("content-type: text/event-stream"), raw);
    assert(raw.canFind("event: greeting\ndata: first\n\n"), raw);
    assert(raw.canFind("id: 7\nevent: count\nretry: 250\ndata: second\n\n: bye\n\n"), raw);
    foreach (i; 0 .. 100)
    {
        if (atomicLoad(closedSends) == 1)
            break;
        Thread.sleep(dur!"msecs"(10));
    }
    assert(atomicLoad(closedSends) == 1, "a send after close must throw");
    writeln("ok: SSE stream mode outliving the handler, use after close rejected");
}

void testDeferred()
{
    shared int secondCompletion = -1;
    shared int lostToAbort = -1;
    auto srv = Server.start((ref App app) {
        app.get("/later", (Request req, Response res) {
            auto name = req.queryParam("name").idup;
            auto handle = req.defer(res);
            new Thread({
                Thread.sleep(dur!"msecs"(30));
                const first = handle.respond(202, "text/plain", "later " ~ name);
                // Double completion: the second call must lose and stay safe.
                const second = handle.respond(200, "text/plain", "again");
                const third = handle.abort(500);
                atomicStore(secondCompletion, (first ? 0 : 100) + (second ? 10 : 0) + (third ? 1 : 0));
                assert(!handle.pending);
            }).start();
        });
        app.get("/built", (Request req, Response res) {
            auto handle = req.defer(res);
            new Thread({
                // Built on the completing thread, as respondWith requires.
                auto own = OwnedResponse.create();
                own.send(201, "application/json", `{"built":true}`);
                own.header("X-Built", "yes");
                const ok = handle.respondWith(own);
                assert(ok && own.ptr is null);
                auto spare = OwnedResponse.create();
                assert(!handle.respondWith(spare) && spare.ptr !is null);
            }).start();
        });
        app.get("/abort", (Request req, Response res) {
            auto handle = req.defer(res);
            new Thread({
                const aborted = handle.abort(503);
                atomicStore(lostToAbort, aborted && !handle.respond(200, null, "x") ? 1 : 0);
            }).start();
        });
        app.get("/timeout", (Request req, Response res) {
            auto handle = req.defer(res);
            handle.timeout(100);
            // Nobody completes: the timer answers 504. Drop our reference.
            handle.forget();
            assert(!handle.pending && !handle.abort(500));
        });
        app.get("/inline", (Request req, Response res) {
            auto handle = req.defer(res);
            handle.waitDispatched(); // returns at once on the dispatch thread
            assert(handle.respond(200, "text/plain", "inline"));
        });
    });
    scope (exit)
        srv.stop();

    auto r = get(srv.port, "/later?name=d");
    assert(r.status == 202 && r.body == "later d", r.head ~ r.body);
    foreach (i; 0 .. 100)
    {
        if (atomicLoad(secondCompletion) >= 0)
            break;
        Thread.sleep(dur!"msecs"(10));
    }
    assert(atomicLoad(secondCompletion) == 0, "only the first completion may win");

    r = get(srv.port, "/built");
    assert(r.status == 201 && r.body == `{"built":true}` && r.head.toLower.canFind("x-built: yes"), r.head);

    r = get(srv.port, "/abort");
    assert(r.status == 503, r.head);
    foreach (i; 0 .. 100)
    {
        if (atomicLoad(lostToAbort) >= 0)
            break;
        Thread.sleep(dur!"msecs"(10));
    }
    assert(atomicLoad(lostToAbort) == 1);

    r = get(srv.port, "/timeout");
    assert(r.status == 504, r.head);

    r = get(srv.port, "/inline");
    assert(r.status == 200 && r.body == "inline", r.head);
    writeln("ok: deferred responses (respond, respondWith, abort, timeout, double completion)");
}
