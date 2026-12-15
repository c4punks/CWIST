// CWIST hello world in D: `dub run` in example/d-hello, then
// curl http://127.0.0.1:8080/ and curl http://127.0.0.1:8080/users/42.
import cwist;
import std.conv : to;
import std.process : environment;
import std.stdio : writeln;

void main()
{
    auto app = App.create();
    app.use((Request req, Response res, Next next) {
        res.header("X-Powered-By", "CWIST D");
        next();
    });
    app.get("/", (Request req, Response res) {
        res.send(200, "text/plain", "Hello, World!");
    });
    app.get("/users/:id", (Request req, Response res) {
        res.send(200, "text/plain", "user " ~ req.pathParam("id"));
    });
    // PORT overrides the default 8080.
    const port = environment.get("PORT", "8080").to!ushort;
    writeln("Listening on http://127.0.0.1:", port, " (press Ctrl-C to stop)");
    app.listen(port);
}
