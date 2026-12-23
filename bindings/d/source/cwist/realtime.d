/**
 * Realtime: a minimal `Reactor`, GraphQL (queries, mutations and graphql-ws
 * subscriptions), the live message runtime and WebRTC data channels.
 *
 * JSON values cross the boundary as `std.json.JSONValue`: resolver arguments
 * are converted from cJSON, results are converted back.
 */
module cwist.realtime;

import cwist.app : App;
import cwist.base;
import cwist.c;
import cwist.http;

import core.atomic : atomicLoad, atomicOp, atomicStore, cas;
import std.json : JSONValue;

// --- Reactor ---------------------------------------------------------------------------

private struct PostNode
{
    cwist_reactor_post_t node; // first member: the C side links through it
    void delegate() dg;
}

private extern (C) void runPosted(void* ctx) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    auto n = cast(PostNode*) ctx;
    try
        n.dg();
    catch (Throwable)
    {
        // Nothing to report to: the reactor keeps running.
    }
    unrootBox(n);
}

private extern (C) void stopPosted(void* ctx) nothrow
{
    try
        cwist_reactor_stop(cast(cwist_reactor_t*) ctx);
    catch (Throwable)
    {
    }
}

/**
 * An event loop for the pieces that need one of their own (graphql-ws
 * connections, a WebRTC context on a shared loop). Only the application
 * surface is wrapped: create, run, stop, post. The fd and timer primitives
 * stay in the raw API.
 *
 * `run` blocks its thread; `stop` and `post` may be called from any thread.
 *
 * Teardown. A reactor does not know its connections: `close` neither closes
 * them nor runs their close callbacks, and closing a reactor that still has
 * WebSocket connections attached is a use after free. Whoever attached
 * them (`GraphqlWs.attach`) ends them, in this order:
 *
 * 1. Stop attaching new connections.
 * 2. End every attached connection while `run` is still running: let the
 *    peer close it, or close it from the loop's thread (`post`).
 * 3. After the last connection is gone, call `stop`.
 * 4. Join the thread that called `run`.
 * 5. Call `close`, then close what the connections referred to
 *    (`GraphqlWs`, then its `GraphqlSchema`).
 *
 * By default `run` also returns when the process-wide shutdown flag clears
 * (SIGTERM, SIGINT, `shutdown()`), with connections still attached. Call
 * `ignoreGlobalShutdown` before `run` to follow the order above instead.
 */
final class Reactor
{
    private cwist_reactor_t* raw;
    private cwist_reactor_post_t* stopNode; // C memory: used from a finalizer too
    private shared bool stopRequested;
    private BoxList boxes;

    private this() @safe
    {
    }

    static Reactor create() @trusted
    {
        import core.stdc.stdlib : calloc;

        auto r = new Reactor;
        r.raw = cwist_reactor_create();
        if (r.raw is null)
            throw new CwistException("cwist_reactor_create failed");
        r.stopNode = cast(cwist_reactor_post_t*) calloc(1, cwist_reactor_post_t.sizeof);
        if (r.stopNode is null)
        {
            cwist_reactor_destroy(r.raw);
            r.raw = null;
            throw new CwistException("out of memory");
        }
        return r;
    }

    ~this() @trusted
    {
        close();
    }

    cwist_reactor_t* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    private cwist_reactor_t* live() @safe
    {
        if (raw is null)
            throw new CwistException("reactor is closed");
        return raw;
    }

    /**
     * Makes `run` return only on `stop`, not when the process-wide shutdown
     * flag clears. Call it before `run`, on the thread that sets the
     * reactor up. It cannot be undone.
     */
    Reactor ignoreGlobalShutdown() @trusted
    {
        cwist_reactor_ignore_global_shutdown(live());
        return this;
    }

    /// Runs the loop on the calling thread until `stop` (or process shutdown, see above).
    void run() @trusted
    {
        cwist_reactor_run(live());
    }

    /// Asks the loop to return from `run` (any thread). Idempotent.
    void stop() @trusted
    {
        auto r = live();
        if (!cas(&stopRequested, false, true))
            return;
        stopNode.cb = &stopPosted;
        stopNode.ctx = r;
        if (!cwist_reactor_post(r, stopNode))
        {
            atomicStore(stopRequested, false);
            throw new CwistException("cwist_reactor_post failed");
        }
    }

    /**
     * Runs `dg` on the loop's thread (any thread may call this). Returns
     * false when the post queue refused it. An exception from `dg` is
     * dropped.
     */
    bool post(void delegate() dg) @trusted
    {
        import core.memory : GC;

        auto r = live();
        auto n = new PostNode;
        n.dg = dg;
        n.node.cb = &runPosted;
        n.node.ctx = n;
        GC.addRoot(n);
        GC.setAttr(n, GC.BlkAttr.NO_MOVE);
        if (!cwist_reactor_post(r, &n.node))
        {
            GC.removeRoot(n);
            return false;
        }
        return true;
    }

    package void keep(void* box) nothrow @trusted
    {
        boxes.add(box);
    }

    /// Destroys the loop. Call after `run` returned. Idempotent.
    void close() @trusted nothrow
    {
        import core.stdc.stdlib : free;

        auto r = raw;
        raw = null;
        if (r !is null)
        {
            try
                cwist_reactor_destroy(r);
            catch (Throwable)
            {
            }
        }
        if (stopNode !is null)
        {
            free(stopNode);
            stopNode = null;
        }
        boxes.releaseAll();
    }
}

// --- GraphQL -----------------------------------------------------------------------------

/**
 * Resolves one top-level field. `args` and `variables` are JSON objects or
 * JSON null. A resolver that throws resolves its field to `null` (the C
 * resolver interface has no error channel).
 */
alias GraphqlResolver = JSONValue delegate(JSONValue args, JSONValue variables);

private extern (C) cJSON* resolverTrampoline(cJSON* args, cJSON* variables, void* ctx) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
        return toCJson((cast(Box!GraphqlResolver*) ctx).fn(fromCJson(args), fromCJson(variables)));
    catch (Throwable)
        return null;
}

/**
 * A GraphQL schema: top-level query and mutation resolvers. Owns the C
 * schema; resolvers stay alive until `close`. Register resolvers before
 * serving; `execute` and `serve` may then run on several threads.
 */
final class GraphqlSchema
{
    private cwist_graphql_schema_t* raw;
    private BoxList boxes;

    private this() @safe
    {
    }

    static GraphqlSchema create() @trusted
    {
        auto s = new GraphqlSchema;
        s.raw = cwist_graphql_schema_create();
        if (s.raw is null)
            throw new CwistException("cwist_graphql_schema_create failed");
        return s;
    }

    ~this() @trusted
    {
        close();
    }

    cwist_graphql_schema_t* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    private cwist_graphql_schema_t* live() @safe
    {
        if (raw is null)
            throw new CwistException("GraphQL schema is closed");
        return raw;
    }

    /// Registers or replaces a Query field.
    GraphqlSchema addQuery(scope const(char)[] field, GraphqlResolver resolver) @trusted
    {
        auto s = live();
        auto f = cz(field);
        auto box = rootBox(resolver);
        if (!cwist_graphql_add_query(s, f, &resolverTrampoline, box))
        {
            unrootBox(box);
            throw new CwistException("invalid GraphQL field name");
        }
        boxes.add(box);
        return this;
    }

    /// Registers or replaces a Mutation field.
    GraphqlSchema addMutation(scope const(char)[] field, GraphqlResolver resolver) @trusted
    {
        auto s = live();
        auto f = cz(field);
        auto box = rootBox(resolver);
        if (!cwist_graphql_add_mutation(s, f, &resolverTrampoline, box))
        {
            unrootBox(box);
            throw new CwistException("invalid GraphQL field name");
        }
        boxes.add(box);
        return this;
    }

    /**
     * Executes a JSON request body (`query`, optional `operationName` and
     * `variables`) and returns the JSON response, which carries `errors`
     * for a failed operation. Throws when the request itself is unusable.
     */
    string execute(scope const(char)[] requestJson) @trusted
    {
        cwist_sstring* out_;
        auto err = cwist_graphql_execute(live(), cz(requestJson), &out_);
        const ok = succeeded(err);
        if (out_ is null)
            throw new CwistException("invalid GraphQL request");
        auto text = takeSString(out_);
        if (!ok && !text.length)
            throw new CwistException("invalid GraphQL request");
        return text;
    }

    /// Answers a POST request (application/json or application/graphql) into `res`.
    void serve(Request req, Response res) @trusted
    {
        cwist_graphql_serve(live(), req.ptr, res.live());
    }

    /// Destroys the schema and releases its resolvers. Idempotent.
    void close() @trusted nothrow
    {
        auto s = raw;
        raw = null;
        if (s !is null)
        {
            try
                cwist_graphql_schema_destroy(s);
            catch (Throwable)
            {
            }
        }
        boxes.releaseAll();
    }
}

/**
 * Parses a `subscription` operation: its root field and arguments. Returns
 * false when `query` is not a subscription.
 */
bool parseSubscription(scope const(char)[] query, JSONValue variables, out string field, out JSONValue args) @trusted
{
    char[256] name = 0;
    cJSON* argsNode;
    auto vars = variables.isNull ? null : toCJson(variables);
    scope (exit)
        if (vars !is null)
            cJSON_Delete(vars);
    if (!cwist_graphql_parse_subscription(cz(query), vars, name.ptr, name.length, &argsNode))
        return false;
    scope (exit)
        if (argsNode !is null)
            cJSON_Delete(argsNode);
    field = cstr(name.ptr).idup;
    args = fromCJson(argsNode);
    return true;
}

/**
 * Decides what a `subscribe` operation listens to: the broker topics, or
 * null to reject it (the client gets an `error` message). Runs on the
 * reactor thread.
 */
alias GraphqlSubscriber = string[] delegate(JSONValue args, JSONValue variables);

/**
 * Authenticates a graphql-ws connection during `connection_init`.
 * `connectionParams` is the `payload` JSON object (or JSON null). Return
 * true to accept (`connection_ack`), false to reject (close code 4401).
 * A throwing callback rejects the connection.
 */
alias GraphqlWsAuthHandler = bool delegate(JSONValue connectionParams);

private extern (C) bool graphqlWsAuthTrampoline(const(cJSON)* connectionParams, void* ctx) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
        return (cast(Box!GraphqlWsAuthHandler*) ctx).fn(fromCJson(connectionParams));
    catch (Throwable)
        return false;
}

private extern (C) cwist_graphql_event_source_t* subscribeTrampoline(cJSON* args, cJSON* variables, void* ctx) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
    {
        auto topics = (cast(Box!GraphqlSubscriber*) ctx).fn(fromCJson(args), fromCJson(variables));
        if (topics.length == 0)
            return null;
        auto src = cwist_graphql_event_source_create();
        if (src is null)
            return null;
        scope (failure)
            cwist_graphql_event_source_destroy(src);
        foreach (t; topics)
        {
            if (!cwist_graphql_event_source_add_topic(src, cz(t)))
            {
                cwist_graphql_event_source_destroy(src);
                return null;
            }
        }
        return src;
    }
    catch (Throwable)
        return null;
}

/**
 * Publishes an event to the in-process broker (any thread). Each matching
 * subscription receives one `next` message with `payload` as the field
 * value. Returns the number of messages queued.
 */
size_t graphqlPublish(scope const(char)[] topic, JSONValue payload) @trusted
{
    auto node = payload.isNull ? null : toCJson(payload);
    scope (exit)
        if (node !is null)
            cJSON_Delete(node);
    return cwist_graphql_publish(cz(topic), node);
}

/**
 * Serves `gws` on GET `path` of `app` as a WebSocket route, with no reactor
 * or upgrade code of your own (reactor mode, the default of `listen`;
 * classic mode answers 501). An upgrade that does not offer
 * `graphql-transport-ws` gets 400. Middleware, `wsAllowOrigins` and
 * `wsDeflate` apply to the path. Register before `listen`.
 *
 * The app keeps `gws` referenced until it is destroyed; do not `close` it
 * or its schema before that. `graphqlPublish` reaches the connections of
 * the calling process only: `listen` forks its workers, so publish from the
 * worker that should deliver (a handler, or a thread started there), or run
 * one worker. Subscription resolvers run on the worker's reactor thread.
 */
ref App graphqlWs(return ref App app, scope const(char)[] path, GraphqlWs gws) @trusted
{
    if (gws is null)
        throw new CwistException("endpoint is null");
    auto g = gws.live();
    auto gBox = rootBox(gws);
    atomicOp!"+="(gws.externalHolders, 1);
    try
        check(cwist_app_graphql_ws(app.ptr, cz(path), g), "cannot register graphql-ws route");
    catch (Throwable t)
    {
        atomicOp!"-="(gws.externalHolders, 1);
        unrootBox(gBox);
        throw t;
    }
    app.keep(gBox);
    return app;
}

/**
 * A graphql-ws (`graphql-transport-ws`) endpoint for subscriptions. Keeps
 * its schema alive. Connections are sockets you upgraded (`upgrade`) and
 * handed to a `Reactor` (`attach`). `close` only after every attached
 * connection is gone, that is after the reactors have stopped.
 */
final class GraphqlWs
{
    private cwist_graphql_ws_t* raw;
    private GraphqlSchema schema;
    private BoxList boxes;
    // GC-scanned references to every subscriber Box!GraphqlSubscriber* handed
    // to C (all marked NO_MOVE). While an App route or Reactor keeps `this`
    // rooted, these keep subscriber delegates alive even if `close()` already
    // dropped this handle's own C reference while connections remain open.
    private void*[] retainedBoxes;
    private shared size_t externalHolders;

    private this() @safe
    {
    }

    static GraphqlWs create(GraphqlSchema schema) @trusted
    {
        auto g = new GraphqlWs;
        g.schema = schema;
        g.raw = cwist_graphql_ws_create(schema.live());
        if (g.raw is null)
            throw new CwistException("cwist_graphql_ws_create failed");
        return g;
    }

    ~this() @trusted
    {
        // The schema object may already be finalized: only C state is touched.
        close();
    }

    cwist_graphql_ws_t* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    private cwist_graphql_ws_t* live() @safe
    {
        if (raw is null)
            throw new CwistException("graphql-ws endpoint is closed");
        return raw;
    }

    /// Open subscriptions allowed per connection (default 100; 0 = no limit).
    GraphqlWs maxOperations(size_t max) @trusted
    {
        cwist_graphql_ws_set_max_operations(live(), max);
        return this;
    }

    /**
     * Registers an authentication callback invoked on `connection_init`.
     * Passing `null` disables custom authentication. The delegate stays rooted
     * until this endpoint (and any attached connections) are destroyed.
     */
    GraphqlWs onAuth(GraphqlWsAuthHandler handler) @trusted
    {
        auto g = live();
        if (handler is null)
        {
            cwist_graphql_ws_set_auth_cb(g, null, null);
            return this;
        }
        auto box = rootBox(handler);
        boxes.add(box);
        retainedBoxes ~= box;
        cwist_graphql_ws_set_auth_cb(g, &graphqlWsAuthTrampoline, box);
        return this;
    }

    /// Registers or replaces a subscription field.
    GraphqlWs addSubscription(scope const(char)[] field, GraphqlSubscriber subscriber) @trusted
    {
        auto g = live();
        auto f = cz(field);
        auto box = rootBox(subscriber);
        if (!cwist_graphql_ws_add_subscription(g, f, &subscribeTrampoline, box))
        {
            unrootBox(box);
            throw new CwistException("invalid subscription field name");
        }
        boxes.add(box);
        retainedBoxes ~= box;
        return this;
    }

    /**
     * Validates an upgrade that offers `graphql-transport-ws` and fills
     * `res` with the 101 reply (or the refusal), without sending. `origins`
     * null applies the default Origin check.
     */
    static bool upgradeResponse(Request req, Response res, scope const(string)[] origins = null) @trusted
    {
        if (res.isDeferred)
            return false;
        if (origins is null)
            return cwist_graphql_ws_upgrade_response(req.ptr, res.ptr);
        return cwist_graphql_ws_upgrade_response_ex(req.ptr, res.ptr, czArray(origins), origins.length);
    }

    /// Performs the handshake on a connected socket and sends the reply. `attach` it next.
    static bool upgrade(Request req, int fd, scope const(string)[] origins = null) @system
    {
        if (origins is null)
            return cwist_graphql_ws_upgrade(req.ptr, fd);
        return cwist_graphql_ws_upgrade_ex(req.ptr, fd, czArray(origins), origins.length);
    }

    /**
     * Hands an upgraded socket to `reactor`, which owns it from here on
     * (also when this fails: the socket is closed then). `initial` holds
     * bytes already read past the upgrade request. A client that does not
     * send `connection_init` within five seconds is closed.
     */
    void attach(int fd, Reactor reactor, scope const(ubyte)[] initial = null) @system
    {
        if (reactor is null)
            throw new CwistException("reactor is null");
        auto g = live();
        auto r = reactor.live();
        auto gBox = rootBox(this);
        atomicOp!"+="(externalHolders, 1);
        if (!cwist_graphql_ws_attach(g, fd, r, initial.ptr, initial.length))
        {
            atomicOp!"-="(externalHolders, 1);
            unrootBox(gBox);
            throw new CwistException("cwist_graphql_ws_attach failed");
        }
        reactor.keep(gBox);
    }

    /// `attach` with the `connection_init` timeout in milliseconds (0 = none).
    void attach(int fd, Reactor reactor, scope const(ubyte)[] initial, ulong initTimeoutMs) @system
    {
        if (reactor is null)
            throw new CwistException("reactor is null");
        auto g = live();
        auto r = reactor.live();
        auto gBox = rootBox(this);
        atomicOp!"+="(externalHolders, 1);
        if (!cwist_graphql_ws_attach_ex(g, fd, r, initial.ptr, initial.length, initTimeoutMs))
        {
            atomicOp!"-="(externalHolders, 1);
            unrootBox(gBox);
            throw new CwistException("cwist_graphql_ws_attach_ex failed");
        }
        reactor.keep(gBox);
    }

    /// Destroys the endpoint. Idempotent.
    void close() @trusted nothrow
    {
        auto g = raw;
        raw = null;
        if (g !is null)
        {
            try
                cwist_graphql_ws_destroy(g);
            catch (Throwable)
            {
            }
        }
        boxes.releaseAll();
        if (atomicLoad(externalHolders) == 0)
        {
            retainedBoxes = null;
            schema = null;
        }
    }
}

// --- Live message runtime ------------------------------------------------------------------

/// Transport of a live message runtime (exactly one).
enum LiveTransport : uint
{
    webSocket = CWIST_LIVEMSG_TRANSPORT_WS,
    webRtc = CWIST_LIVEMSG_TRANSPORT_WEBRTC,
}

/// Message codec.
enum LiveCodec : cwist_livemsg_codec_t
{
    raw = CWIST_LIVEMSG_CODEC_RAW,
    json = CWIST_LIVEMSG_CODEC_JSON,
}

private string liveError(int rc)
{
    import core.stdc.string : strerror;

    return "livemsg: " ~ cstr(strerror(rc < 0 ? -rc : rc)).idup;
}

/// The runtime a peer belongs to, for broadcast and external signaling.
struct LiveRuntime
{
    private cwist_livemsg_ctx* raw;

    /**
     * Calls `visit` for every connected peer. Call it on the transport's
     * reactor thread (inside a runtime callback). An exception from `visit`
     * stops the visits and is rethrown.
     */
    void foreachPeer(scope void delegate(LivePeer) visit) @trusted
    {
        static struct State
        {
            void delegate(LivePeer) visit;
            Throwable failure;
        }

        static extern (C) void each(cwist_livemsg_peer* peer, void* arg) nothrow
        {
            auto st = cast(State*) arg;
            if (st.failure !is null)
                return;
            try
                st.visit(LivePeer(peer));
            catch (Throwable t)
                st.failure = t;
        }

        auto st = State(cast(void delegate(LivePeer)) visit);
        cwist_livemsg_foreach_peer(raw, &each, &st);
        if (st.failure !is null)
            throw st.failure;
    }

    /// Answers an SDP offer received through your own signaling (WebRTC transport).
    string webrtcOffer(scope const(char)[] offerSdp) @trusted
    {
        char* answer;
        const rc = cwist_livemsg_webrtc_offer(raw, cz(offerSdp), &answer);
        if (rc != 0)
            throw new CwistException(liveError(rc));
        return takeCString(answer);
    }
}

/**
 * One connection (a WebSocket, or a WebRTC data channel). A view: valid
 * until its `onDisconnect` returned, and usable on the reactor thread only.
 */
struct LivePeer
{
    private cwist_livemsg_peer* raw;

    cwist_livemsg_peer* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    LiveRuntime runtime() @trusted
    {
        return LiveRuntime(cwist_livemsg_peer_ctx(raw));
    }

    /// Queues a binary message. Returns false when the peer's queue is full.
    bool send(scope const(void)[] data) @trusted
    {
        import core.stdc.errno : EAGAIN;

        const rc = cwist_livemsg_send_raw(raw, data.ptr, data.length);
        if (rc == -EAGAIN)
            return false;
        if (rc != 0)
            throw new CwistException(liveError(rc));
        return true;
    }

    /// Queues a JSON (text) message. Returns false when the peer's queue is full.
    bool sendJson(JSONValue value) @trusted
    {
        import core.stdc.errno : EAGAIN;

        auto node = toCJson(value);
        scope (exit)
            cJSON_Delete(node);
        const rc = cwist_livemsg_send_json(raw, node);
        if (rc == -EAGAIN)
            return false;
        if (rc != 0)
            throw new CwistException(liveError(rc));
        return true;
    }

    /**
     * Scratch memory from the arena of the message being handled; released
     * when the message callback returned. Only valid inside `onMessage`.
     */
    void[] alloc(size_t size) @system
    {
        auto p = cwist_livemsg_alloc(raw, size);
        return p is null ? null : p[0 .. size];
    }
}

/// An incoming message; valid during `onMessage` only.
struct LiveMessage
{
    /// The wire bytes (raw codec). Empty with the JSON codec.
    const(ubyte)[] bytes;
    private cJSON* node;

    /// The decoded message (JSON codec); JSON null with the raw codec.
    JSONValue json() @trusted
    {
        return fromCJson(node);
    }
}

/// Collects the reply to the message being handled.
struct LiveReply
{
    private cwist_livemsg_reply* raw;

    /// Appends bytes to the reply.
    void write(scope const(void)[] data) @trusted
    {
        const rc = cwist_livemsg_reply_write(raw, data.ptr, data.length);
        if (rc != 0)
            throw new CwistException(liveError(rc));
    }

    /// Sets the reply to a serialized JSON value.
    void setJson(JSONValue value) @trusted
    {
        auto node = toCJson(value);
        scope (exit)
            cJSON_Delete(node);
        const rc = cwist_livemsg_reply_set_json(raw, node);
        if (rc != 0)
            throw new CwistException(liveError(rc));
    }
}

/// Settings and callbacks of a live message runtime.
struct LiveConfig
{
    LiveTransport transport = LiveTransport.webSocket;
    LiveCodec codec = LiveCodec.raw;
    ushort port; /// HTTP port (WebSocket upgrades, WebRTC signaling)
    ushort udpPort; /// WebRTC UDP port (0 = ephemeral)
    string wsPath; /// null keeps "/"
    string signalingPath; /// null keeps "/signal"
    bool disableSignaling; /// WebRTC without the built-in HTTP signaling endpoint

    /**
     * Handles one message on the reactor thread. Fill `reply` and return
     * true to answer, false to send nothing. An exception sends nothing and
     * keeps the session.
     */
    bool delegate(LivePeer peer, LiveMessage msg, LiveReply reply) onMessage;
    void delegate(LivePeer peer) onConnect; /// optional
    void delegate(LivePeer peer) onDisconnect; /// optional
}

private struct LiveState
{
    LiveConfig cfg;
    const(char)* wsPath;
    const(char)* signalingPath;
}

private struct LiveStash
{
    const(void)* msg;
    size_t len;
}

private extern (C) int liveProcess(cwist_livemsg_peer* peer, const(void)* msg, size_t len, void** result,
        void* user) nothrow
{
    // Both stages run back to back on the reactor thread: the message is
    // parked in its own arena and handled in the respond stage, where the
    // reply handle exists.
    try
    {
        auto stash = cast(LiveStash*) cwist_livemsg_alloc(peer, LiveStash.sizeof);
        if (stash is null)
            return CWIST_LIVEMSG_NO_REPLY;
        stash.msg = msg;
        stash.len = len;
        *result = stash;
        return CWIST_LIVEMSG_OK;
    }
    catch (Throwable)
        return CWIST_LIVEMSG_NO_REPLY;
}

private extern (C) int liveRespond(cwist_livemsg_peer* peer, void* result, cwist_livemsg_reply* reply,
        void* user) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
    {
        auto st = cast(LiveState*) user;
        auto stash = cast(LiveStash*) result;
        if (stash is null)
            return CWIST_LIVEMSG_NO_REPLY;
        LiveMessage m;
        if (st.cfg.codec == LiveCodec.json)
            m.node = cast(cJSON*) stash.msg;
        else
            m.bytes = stash.msg is null ? null : (cast(const(ubyte)*) stash.msg)[0 .. stash.len];
        return st.cfg.onMessage(LivePeer(peer), m, LiveReply(reply)) ? CWIST_LIVEMSG_OK : CWIST_LIVEMSG_NO_REPLY;
    }
    catch (Throwable)
        return CWIST_LIVEMSG_NO_REPLY;
}

private extern (C) void liveConnect(cwist_livemsg_peer* peer, void* user) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
    {
        auto st = cast(LiveState*) user;
        if (st.cfg.onConnect !is null)
            st.cfg.onConnect(LivePeer(peer));
    }
    catch (Throwable)
    {
    }
}

private extern (C) void liveDisconnect(cwist_livemsg_peer* peer, void* user) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
    {
        auto st = cast(LiveState*) user;
        if (st.cfg.onDisconnect !is null)
            st.cfg.onDisconnect(LivePeer(peer));
    }
    catch (Throwable)
    {
    }
}

/**
 * The live message runtime: whole-message callbacks over WebSocket or a
 * WebRTC data channel. `run` serves in one reactor process until
 * `cwist.shutdown()`; `close` after `run` returned.
 */
final class LiveMsg
{
    private cwist_livemsg_ctx* raw;
    private void* state; // rooted LiveState

    private this() @safe
    {
    }

    static LiveMsg create(LiveConfig cfg) @trusted
    {
        import core.memory : GC;

        if (cfg.onMessage is null)
            throw new CwistException("LiveConfig.onMessage is required");
        auto st = new LiveState(cfg, czOpt(cfg.wsPath), czOpt(cfg.signalingPath));
        GC.addRoot(st);
        GC.setAttr(st, GC.BlkAttr.NO_MOVE);
        auto c = zeroed!cwist_livemsg_config;
        cwist_livemsg_config_init(&c, cfg.transport);
        c.codec = cfg.codec;
        c.port = cfg.port;
        c.udp_port = cfg.udpPort;
        if (st.wsPath !is null)
            c.ws_path = st.wsPath;
        if (cfg.disableSignaling)
            c.signaling_path = null;
        else if (st.signalingPath !is null)
            c.signaling_path = st.signalingPath;
        c.process = &liveProcess;
        c.respond = &liveRespond;
        c.on_connect = &liveConnect;
        c.on_disconnect = &liveDisconnect;
        c.user_data = st;
        auto l = new LiveMsg;
        l.state = st;
        l.raw = cwist_livemsg_create(&c);
        if (l.raw is null)
        {
            GC.removeRoot(st);
            l.state = null;
            throw new CwistException("cwist_livemsg_create failed");
        }
        return l;
    }

    ~this() @trusted
    {
        import core.memory : GC;

        // C teardown may join a WebRTC reactor thread or invoke disconnect
        // callbacks that acquire the GC lock; do not block inside a GC
        // finalizer (call `close()` deterministically instead).
        if (!GC.inFinalizer())
            close();
    }

    cwist_livemsg_ctx* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    private cwist_livemsg_ctx* live() @safe
    {
        if (raw is null)
            throw new CwistException("live message runtime is closed");
        return raw;
    }

    /// Serves until `cwist.shutdown()`. Throws when the listener cannot start.
    void run() @trusted
    {
        const rc = cwist_livemsg_run(live());
        cwist_shutdown_reset();
        if (rc != 0)
            throw new CwistException(liveError(rc));
    }

    /// Broadcast and external signaling entry points.
    LiveRuntime runtime() @safe
    {
        return LiveRuntime(live());
    }

    /// Stops the transports and releases the runtime. Idempotent.
    void close() @trusted nothrow
    {
        auto c = raw;
        raw = null;
        if (c !is null)
        {
            try
                cwist_livemsg_destroy(c);
            catch (Throwable)
            {
            }
        }
        unrootBox(state);
        state = null;
    }
}

// --- WebRTC data channels --------------------------------------------------------------------

/// How a data channel message is typed for the peer.
enum RtcDataType : cwist_webrtc_data_type
{
    binary = CWIST_WEBRTC_DATA_BINARY,
    text = CWIST_WEBRTC_DATA_STRING,
}

/**
 * A WebRTC connection as seen inside a callback: valid for that callback
 * only. `retain` gives a handle that may be kept and used from any thread.
 */
struct RtcConn
{
    private cwist_webrtc_conn* raw;

    cwist_webrtc_conn* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    /// Queues a message on a data channel; false when the connection is closed or its queue is full.
    bool send(ushort channel, scope const(void)[] data, RtcDataType type = RtcDataType.binary) @trusted
    {
        return cwist_webrtc_conn_send(raw, channel, cast(const(ubyte)*) data.ptr, data.length, type) == 0;
    }

    /// Bytes accepted by `send` and not yet handed to SCTP.
    size_t bufferedAmount() @trusted
    {
        return cwist_webrtc_conn_buffered_amount(raw);
    }

    /// Closes the connection (any thread); the close handler runs on the reactor thread.
    void close() @trusted
    {
        cwist_webrtc_conn_close(raw);
    }

    /// Takes a reference so the connection can be used after the callback.
    RtcConnRef retain() @trusted
    {
        cwist_webrtc_conn_retain(raw);
        return new RtcConnRef(raw);
    }
}

/**
 * A retained WebRTC connection. Holds one reference until `release` (or the
 * GC finalizer). After the connection closed, `send` returns false. All
 * methods are thread-safe; calls after `release` throw.
 */
final class RtcConnRef
{
    private cwist_webrtc_conn* raw;
    private shared(uint) lock;

    private this(cwist_webrtc_conn* c) @trusted
    {
        raw = c;
    }

    ~this() @trusted
    {
        release();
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

    private cwist_webrtc_conn* retain() @trusted
    {
        lockState();
        scope (exit)
            unlockState();
        if (raw is null)
            throw new CwistException("connection reference was released");
        cwist_webrtc_conn_retain(raw);
        return raw;
    }

    bool send(ushort channel, scope const(void)[] data, RtcDataType type = RtcDataType.binary) @trusted
    {
        auto c = retain();
        scope (exit)
            cwist_webrtc_conn_release(c);
        return RtcConn(c).send(channel, data, type);
    }

    size_t bufferedAmount() @trusted
    {
        auto c = retain();
        scope (exit)
            cwist_webrtc_conn_release(c);
        return RtcConn(c).bufferedAmount;
    }

    void close() @trusted
    {
        auto c = retain();
        scope (exit)
            cwist_webrtc_conn_release(c);
        RtcConn(c).close();
    }

    /// Drops the reference. Idempotent.
    void release() @trusted nothrow
    {
        cwist_webrtc_conn* c;
        lockState();
        c = raw;
        raw = null;
        unlockState();
        if (c !is null)
        {
            try
                cwist_webrtc_conn_release(c);
            catch (Throwable)
            {
            }
        }
    }
}

alias RtcMessageHandler = void delegate(RtcConn conn, ushort channel, const(ubyte)[] data, RtcDataType type);
alias RtcChannelHandler = void delegate(RtcConn conn, ushort channel, const(char)[] label);
alias RtcCloseHandler = void delegate(RtcConn conn);

private extern (C) void rtcMessage(cwist_webrtc_conn* conn, ushort channel, const(ubyte)* data, size_t len,
        cwist_webrtc_data_type type, void* user) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
        (cast(Box!RtcMessageHandler*) user).fn(RtcConn(conn), channel, data is null ? null : data[0 .. len],
                cast(RtcDataType) type);
    catch (Throwable)
    {
    }
}

private extern (C) void rtcChannel(cwist_webrtc_conn* conn, ushort channel, const(char)* label, void* user) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
        (cast(Box!RtcChannelHandler*) user).fn(RtcConn(conn), channel, cstr(label));
    catch (Throwable)
    {
    }
}

private extern (C) void rtcClose(cwist_webrtc_conn* conn, void* user) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
        (cast(Box!RtcCloseHandler*) user).fn(RtcConn(conn));
    catch (Throwable)
    {
    }
}

/**
 * A WebRTC data channel server (ICE-lite, DTLS, SCTP) on one UDP port.
 * Callbacks run on the context's reactor thread; `handleOffer` and `close`
 * may be called from any thread. Set the handlers before the first offer.
 * A context belongs to the process that created it.
 *
 * Teardown: call `close()` deterministically. When created with `createOn`,
 * call `close()` while the borrowed `Reactor` is still running, before
 * stopping and closing that reactor. GC finalization skips blocking C
 * teardown to avoid deadlocking with callbacks on the reactor thread.
 */
final class WebRtc
{
    private cwist_webrtc_ctx* raw;
    private Reactor borrowedReactor;
    private BoxList boxes;

    private this() @safe
    {
    }

    /// A context with its own reactor thread; `port` 0 picks a free UDP port.
    static WebRtc create(ushort port = 0) @trusted
    {
        auto w = new WebRtc;
        w.raw = cwist_webrtc_ctx_new(port);
        if (w.raw is null)
            throw new CwistException("cwist_webrtc_ctx_new failed");
        return w;
    }

    /// A context on a reactor you run; it must keep running until `close` returned.
    static WebRtc createOn(Reactor reactor, ushort port = 0) @trusted
    {
        if (reactor is null)
            throw new CwistException("reactor is null");
        auto w = new WebRtc;
        w.raw = cwist_webrtc_ctx_new_on(reactor.live(), port);
        if (w.raw is null)
            throw new CwistException("cwist_webrtc_ctx_new_on failed");
        w.borrowedReactor = reactor;
        return w;
    }

    ~this() @trusted
    {
        import core.memory : GC;

        // `cwist_webrtc_ctx_free` waits on the reactor thread and invokes
        // close callbacks that acquire the GC lock, and `borrowedReactor`
        // may already be finalized during GC; skip in finalizers.
        if (!GC.inFinalizer())
            close();
    }

    cwist_webrtc_ctx* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    private cwist_webrtc_ctx* live() @safe
    {
        if (raw is null)
            throw new CwistException("WebRTC context is closed");
        return raw;
    }

    /// The UDP port the context is bound to.
    ushort port() @trusted
    {
        return cwist_webrtc_ctx_port(live());
    }

    /// Local certificate fingerprint (SHA-256, colon-separated hex).
    string fingerprint() @trusted
    {
        return cstr(cwist_webrtc_ctx_fingerprint(live())).idup;
    }

    /// Connections whose SCTP association is up.
    int connectionCount() @trusted
    {
        return cwist_webrtc_ctx_connection_count(live());
    }

    WebRtc onMessage(RtcMessageHandler h) @trusted
    {
        auto c = live();
        auto box = rootBox(h);
        boxes.add(box);
        cwist_webrtc_ctx_set_message_handler(c, &rtcMessage, box);
        return this;
    }

    WebRtc onChannel(RtcChannelHandler h) @trusted
    {
        auto c = live();
        auto box = rootBox(h);
        boxes.add(box);
        cwist_webrtc_ctx_set_channel_handler(c, &rtcChannel, box);
        return this;
    }

    WebRtc onClose(RtcCloseHandler h) @trusted
    {
        auto c = live();
        auto box = rootBox(h);
        boxes.add(box);
        cwist_webrtc_ctx_set_close_handler(c, &rtcClose, box);
        return this;
    }

    /// Answers a browser SDP offer; the connection then completes on the reactor thread.
    string handleOffer(scope const(char)[] offerSdp) @trusted
    {
        auto buf = new char[8192];
        if (cwist_webrtc_handle_offer(live(), cz(offerSdp), buf.ptr, buf.length) != 0)
            throw new CwistException("invalid SDP offer");
        return cstr(buf.ptr).idup;
    }

    /// Closes every connection and frees the context. Idempotent.
    void close() @trusted nothrow
    {
        auto c = raw;
        raw = null;
        if (c !is null)
        {
            try
                cwist_webrtc_ctx_free(c);
            catch (Throwable)
            {
            }
        }
        borrowedReactor = null;
        boxes.releaseAll();
    }
}

// --- Tests -------------------------------------------------------------------------------------

unittest
{
    import core.thread : Thread;

    auto reactor = Reactor.create();
    auto runner = new Thread({ reactor.run(); });
    runner.start();
    shared int ran;
    assert(reactor.post({ atomicStore(ran, 1); }));
    assert(reactor.post({ throw new Exception("dropped"); }));
    foreach (i; 0 .. 200)
    {
        if (atomicLoad(ran))
            break;
        Thread.sleep(imported!"core.time".dur!"msecs"(5));
    }
    assert(atomicLoad(ran) == 1);
    reactor.stop();
    reactor.stop(); // idempotent
    runner.join();
    reactor.close();
    reactor.close();
    assert(throws({ reactor.run(); }));
    assert(throws({ reactor.post({}); }));
}

unittest
{
    import std.algorithm : canFind;
    import std.json : parseJSON;

    auto schema = GraphqlSchema.create();
    int counter;
    schema.addQuery("hello", (JSONValue args, JSONValue vars) {
        auto name = args.isNull || "name" !in args ? "world" : args["name"].str;
        return JSONValue("hi " ~ name);
    });
    schema.addQuery("boom", (JSONValue args, JSONValue vars) {
        if (counter >= 0)
            throw new Exception("resolver failed");
        return JSONValue(null);
    });
    schema.addMutation("bump", (JSONValue args, JSONValue vars) {
        counter += cast(int) vars["by"].integer;
        return JSONValue(["count": JSONValue(counter)]);
    });
    assert(throws({ schema.addQuery("not a name", (JSONValue a, JSONValue v) => JSONValue(1)); }));

    import core.memory : GC;

    GC.collect();
    auto r = parseJSON(schema.execute(`{"query":"{ hello(name: \"d\") }"}`));
    assert(r["data"]["hello"].str == "hi d", r.toString);
    r = parseJSON(schema.execute(`{"query":"mutation M($by: Int) { bump }","variables":{"by":3}}`));
    assert(r["data"]["bump"]["count"].integer == 3, r.toString);
    // A throwing resolver resolves its field to null; nothing unwinds into C.
    auto failed = parseJSON(schema.execute(`{"query":"{ boom }"}`));
    assert(failed["data"]["boom"].isNull, failed.toString);
    assert(throws({ schema.execute("not json"); }));

    auto req = OwnedRequest.parse("POST /graphql HTTP/1.1\r\nHost: h\r\nContent-Type: application/json\r\n"
            ~ "Content-Length: 21\r\n\r\n" ~ `{"query":"{ hello }"}`);
    auto res = OwnedResponse.create();
    schema.serve(req, res);
    assert(res.status == 200 && (cast(const(char)[]) res.body).canFind("hi world"), (cast(const(char)[]) res.body).idup);

    string field;
    JSONValue args;
    assert(parseSubscription(`subscription { ticks(room: "a") }`, JSONValue(null), field, args));
    assert(field == "ticks" && args["room"].str == "a");
    assert(parseSubscription(`subscription S($r: String) { ticks(room: $r) }`, parseJSON(`{"r":"b"}`), field, args));
    assert(args["room"].str == "b");
    assert(!parseSubscription("{ hello }", JSONValue(null), field, args));

    auto gws = GraphqlWs.create(schema);
    gws.maxOperations(4).onAuth((JSONValue params) => !params.isNull && "token" in params)
        .onAuth(null)
        .addSubscription("ticks", (JSONValue a, JSONValue v) => ["ticks"]);
    assert(throws({ gws.addSubscription("", (JSONValue a, JSONValue v) => ["x"]); }));
    auto up = OwnedRequest.parse("GET /graphql HTTP/1.1\r\nHost: h\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            ~ "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n"
            ~ "Sec-WebSocket-Protocol: graphql-transport-ws\r\nOrigin: https://app.example\r\n\r\n");
    auto ok = OwnedResponse.create();
    assert(GraphqlWs.upgradeResponse(up, ok, ["https://app.example"]));
    assert(ok.header("Sec-WebSocket-Protocol") == "graphql-transport-ws");
    auto no = OwnedResponse.create();
    assert(!GraphqlWs.upgradeResponse(up, no));
    // Nobody subscribed yet.
    assert(graphqlPublish("ticks", JSONValue(1)) == 0);
    gws.close();
    gws.close();
    assert(throws({ gws.maxOperations(1); }));
    schema.close();
    assert(throws({ schema.execute("{}"); }));
}

unittest
{
    import std.algorithm : canFind;

    enum offer = "v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\na=group:BUNDLE 0\r\n"
        ~ "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\nc=IN IP4 0.0.0.0\r\n"
        ~ "a=ice-ufrag:offrfrag\r\na=ice-pwd:offpassword0123456789012\r\n"
        ~ "a=fingerprint:sha-256 AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:"
        ~ "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99\r\n"
        ~ "a=setup:active\r\na=mid:0\r\na=sctp-port:5000\r\na=max-message-size:262144\r\n";

    auto rtc = WebRtc.create();
    assert(rtc.port != 0);
    assert(rtc.fingerprint.length == 95, rtc.fingerprint);
    rtc.onMessage((RtcConn conn, ushort ch, const(ubyte)[] data, RtcDataType type) {
        conn.send(ch, data, type);
    }).onChannel((RtcConn conn, ushort ch, const(char)[] label) {}).onClose((RtcConn conn) {});
    auto answer = rtc.handleOffer(offer);
    assert(answer.canFind("a=setup:passive") && answer.canFind("a=ice-lite") && answer.canFind("a=candidate:"), answer);
    assert(rtc.connectionCount == 0);
    assert(throws({ rtc.handleOffer("not sdp"); }));
    rtc.close();
    rtc.close();
    assert(throws({ rtc.port; }));

    // A context on a caller-run reactor.
    import core.thread : Thread;

    auto reactor = Reactor.create();
    auto runner = new Thread({ reactor.run(); });
    runner.start();
    auto shared_ = WebRtc.createOn(reactor);
    assert(shared_.port != 0);
    shared_.close();
    reactor.stop();
    runner.join();
    reactor.close();
}

unittest
{
    import core.thread : Thread;
    import core.time : dur;

    // A reactor that ignores process shutdown still stops on `stop`.
    auto reactor = Reactor.create();
    reactor.ignoreGlobalShutdown();
    shared bool ran;
    auto runner = new Thread({ reactor.run(); });
    runner.start();
    assert(reactor.post({ atomicStore(ran, true); }));
    foreach (i; 0 .. 200)
    {
        if (atomicLoad(ran))
            break;
        Thread.sleep(dur!"msecs"(10));
    }
    assert(atomicLoad(ran));
    reactor.stop();
    runner.join();
    reactor.close();
    assert(throws({ reactor.ignoreGlobalShutdown(); }));

    // graphql-ws as an app route: registration and its failure paths.
    auto schema = GraphqlSchema.create();
    auto gws = GraphqlWs.create(schema);
    {
        auto app = App.create();
        app.graphqlWs("/subs", gws);
        assert(throws({ app.graphqlWs("/a\0b", gws); }));
        assert(throws({ app.graphqlWs("/subs", null); }));
    }
    gws.close();
    assert(throws({ auto app = App.create(); app.graphqlWs("/subs", gws); }));
    schema.close();
}
