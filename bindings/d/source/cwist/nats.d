/// The NATS client: connect, publish, one subscription per handle.
module cwist.nats;

import cwist.base;
import cwist.c;

/// Called for each message, from `Nats.dispatch` or the client's delivery thread.
alias NatsMessageHandler = void delegate(const(char)[] subject, const(ubyte)[] data);

private extern (C) void natsTrampoline(const(char)* subject, const(char)* data, size_t len, void* ctx) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
        (cast(Box!NatsMessageHandler*) ctx).fn(cstr(subject), data is null ? null : (cast(const(ubyte)*) data)[0 .. len]);
    catch (Throwable)
    {
        // No error path for a message: it is dropped.
    }
}

/**
 * A NATS connection with at most one subscription. Non-copyable. `close`
 * waits for a running message callback; do not call it from the callback.
 */
struct Nats
{
    private cwist_nats_t* raw;
    private void* box;

    @disable this(this);

    /// Connects to a server URL such as "nats://127.0.0.1:4222". Throws on failure.
    static Nats connect(scope const(char)[] url) @trusted
    {
        Nats n;
        check(cwist_nats_connect(&n.raw, cz(url)), "cannot connect to NATS");
        if (n.raw is null)
            throw new CwistException("cannot connect to NATS");
        return n;
    }

    ~this() @trusted
    {
        close();
    }

    cwist_nats_t* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    private cwist_nats_t* live() @safe
    {
        if (raw is null)
            throw new CwistException("NATS connection is closed");
        return raw;
    }

    /**
     * Subscribes to `subject`. A handle supports one subscription: a
     * second call throws and leaves the first in place. An exception from
     * `handler` drops that message.
     */
    void subscribe(scope const(char)[] subject, NatsMessageHandler handler) @trusted
    {
        auto n = live();
        auto subj = cz(subject);
        auto b = rootBox(handler);
        auto err = cwist_nats_subscribe(n, subj, &natsTrampoline, b);
        if (!succeeded(err))
        {
            unrootBox(b);
            throw new CwistException("cannot subscribe (one subscription per connection)");
        }
        box = b;
    }

    /// Publishes a text message.
    void publish(scope const(char)[] subject, scope const(char)[] data) @trusted
    {
        check(cwist_nats_publish_string(live(), cz(subject), cz(data)), "NATS publish failed");
    }

    /// Publishes a binary payload without forcing a per-message flush RTT.
    /// Call `flush` when batch delivery confirmation is needed.
    void publishBytes(scope const(char)[] subject, scope const(void)[] data) @trusted
    {
        check(cwist_nats_publish_bytes(live(), cz(subject), data.ptr, data.length),
                "NATS publishBytes failed");
    }

    /// Flushes buffered outgoing messages (`timeoutMs` 0 uses the library default).
    void flush(int timeoutMs = 0) @trusted
    {
        check(cwist_nats_flush(live(), timeoutMs), "NATS flush failed");
    }

    /**
     * Unsubscribes and destroys the active subscription. Waits until any
     * in-flight message callback returns. Do not call from inside the callback.
     */
    void unsubscribe() @trusted
    {
        check(cwist_nats_unsubscribe(live()), "NATS unsubscribe failed");
        unrootBox(box);
        box = null;
    }

    /// Delivers pending messages to the subscription handler.
    void dispatch() @trusted
    {
        cwist_nats_dispatch(live());
    }

    /// The underlying cnats `natsConnection*`, borrowed.
    natsConnection* native() @trusted
    {
        return cwist_nats_native(live());
    }

    /// Disconnects after a running callback returned. Idempotent.
    void close() @trusted
    {
        if (raw !is null)
        {
            cwist_nats_destroy(raw);
            raw = null;
        }
        unrootBox(box);
        box = null;
    }
}

unittest
{
    assert(throws({ auto n = Nats.connect("nats://127.0.0.1:1"); }));
    Nats none;
    assert(throws({ none.publish("s", "d"); }));
    assert(throws({ none.publishBytes("s", cast(const(ubyte)[]) [1, 2, 3]); }));
    assert(throws({ none.flush(100); }));
    assert(throws({ none.unsubscribe(); }));
    assert(throws({ none.subscribe("s", (const(char)[] s, const(ubyte)[] d) {}); }));
    assert(throws({ none.dispatch(); }));
    none.close();
}
