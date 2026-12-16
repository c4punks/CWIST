/**
 * Sequenced payloads: splitting a message into numbered chunks, reassembly
 * in any order with the list of missing chunks, and the authenticated
 * envelope around a chunk.
 *
 * `SeqAssembler` and `SeqAuth` are not thread safe.
 */
module cwist.seq;

import cwist.base;
import cwist.c;

/// Size of the sequence header in front of every chunk.
enum seqHeaderSize = CWIST_SEQ_HEADER_SIZE;
/// Size of the authenticated envelope header.
enum seqAuthHeaderSize = CWIST_SEQ_AUTH_HEADER_SIZE;

/// One parsed chunk. `payload` points into the bytes that were parsed.
struct SeqChunk
{
    /// 1-based sequence number.
    ushort seq;
    /// Number of chunks in the message.
    ushort total;
    /// Payload size of a full chunk.
    ushort chunkSize;
    /// The payload of this chunk (borrowed).
    const(ubyte)[] payload;
}

private SeqChunk fromRaw(ref const cwist_seq_chunk_t c) @system pure nothrow @nogc
{
    return SeqChunk(c.seq, c.total, c.chunk_size, c.payload is null ? null : c.payload[0 .. c.payload_len]);
}

private cwist_seq_chunk_t toRaw(ref const SeqChunk c) @trusted
{
    if (c.payload.length > ushort.max)
        throw new CwistException("chunk payload too large");
    auto r = zeroed!cwist_seq_chunk_t();
    r.seq = c.seq;
    r.total = c.total;
    r.payload_len = cast(ushort) c.payload.length;
    r.chunk_size = c.chunkSize;
    r.payload = c.payload.ptr;
    return r;
}

/// Splits `data` into chunks of at most `chunkPayloadSize` payload bytes, each with its header.
ubyte[][] seqSplit(scope const(void)[] data, ushort chunkPayloadSize = CWIST_SEQ_DEFAULT_CHUNK_PAYLOAD) @trusted
{
    auto msg = zeroed!cwist_seq_message_t();
    if (!cwist_seq_split(cast(const(ubyte)*) data.ptr, data.length, chunkPayloadSize, &msg))
        throw new CwistException("cwist_seq_split failed");
    scope (exit)
        cwist_seq_message_free(&msg);
    auto chunks = new ubyte[][msg.count];
    foreach (i; 0 .. msg.count)
        chunks[i] = msg.chunks[i][0 .. msg.chunk_lens[i]].dup;
    return chunks;
}

/// Parses one chunk. False when `data` is not a valid header and payload. `chunk.payload` borrows `data`.
bool seqParse(return scope const(ubyte)[] data, out SeqChunk chunk) @trusted
{
    auto raw = zeroed!cwist_seq_chunk_t();
    if (!cwist_seq_chunk_parse(data.ptr, data.length, &raw))
        return false;
    chunk = fromRaw(raw);
    return true;
}

/// The 8 byte header of one chunk.
ubyte[seqHeaderSize] seqHeader(ushort seq, ushort total, ushort payloadLength, ushort chunkSize) @trusted
{
    ubyte[seqHeaderSize] h;
    cwist_seq_chunk_build_header(h.ptr, seq, total, payloadLength, chunkSize);
    return h;
}

/// Reassembles one message at a time from chunks in any order. Owns the C assembler; non-copyable.
struct SeqAssembler
{
    private cwist_seq_assembler_t* raw;

    @disable this(this);

    /// A new assembler. A non-zero `maxDataLength` refuses messages that could exceed it.
    static SeqAssembler create(size_t maxDataLength = 0) @trusted
    {
        SeqAssembler a;
        a.raw = maxDataLength == 0 ? cwist_seq_assembler_create() : cwist_seq_assembler_create_limited(maxDataLength);
        if (a.raw is null)
            throw new CwistException("cwist_seq_assembler_create failed");
        return a;
    }

    ~this() @trusted
    {
        close();
    }

    /// Destroys the assembler. Calling it again does nothing.
    void close() @trusted
    {
        if (raw !is null)
        {
            cwist_seq_assembler_destroy(raw);
            raw = null;
        }
    }

    private cwist_seq_assembler_t* live() @safe
    {
        if (raw is null)
            throw new CwistException("assembler is closed");
        return raw;
    }

    /// Feeds a parsed chunk. True when accepted (a duplicate is accepted and ignored).
    bool feed(const SeqChunk chunk) @trusted
    {
        auto a = live();
        auto c = toRaw(chunk);
        return cwist_seq_assembler_feed(a, &c);
    }

    /// Parses and feeds a chunk as received. False when it is malformed or refused.
    bool feed(scope const(ubyte)[] data) @trusted
    {
        auto a = live();
        auto c = zeroed!cwist_seq_chunk_t();
        return cwist_seq_chunk_parse(data.ptr, data.length, &c) && cwist_seq_assembler_feed(a, &c);
    }

    /// True when every chunk has arrived.
    bool complete() @trusted
    {
        return cwist_seq_assembler_is_complete(live());
    }

    /// The sequence numbers still missing (to ask for again); empty before the first chunk.
    ushort[] missing() @trusted
    {
        auto a = live();
        auto list = new ushort[cwist_seq_assembler_recovery_targets(a, null, 0)];
        if (list.length)
            list.length = cwist_seq_assembler_recovery_targets(a, list.ptr, list.length);
        return list;
    }

    /// The message, borrowed until `reset` or `close`; null while incomplete.
    const(ubyte)[] data() @trusted
    {
        const(ubyte)* p;
        size_t n;
        if (!cwist_seq_assembler_get_data(live(), &p, &n))
            return null;
        return p is null ? [] : p[0 .. n];
    }

    /// Starts over for a new message.
    void reset() @trusted
    {
        cwist_seq_assembler_reset(live());
    }
}

/// `count` cryptographically random bytes (message ids, nonces).
ubyte[] seqAuthRandom(size_t count) @trusted
{
    auto buf = new ubyte[count];
    if (count && !cwist_seq_auth_random(buf.ptr, count))
        throw new CwistException("cwist_seq_auth_random failed");
    return buf;
}

/// What `SeqAuth.unwrap` found in an envelope. `chunk.payload` borrows the envelope bytes.
struct SeqAuthFragment
{
    ubyte[CWIST_SEQ_AUTH_MESSAGE_ID_SIZE] messageId;
    ubyte[CWIST_SEQ_AUTH_NONCE_SIZE] nonce;
    SeqChunk chunk;
}

/**
 * The authenticated envelope: each chunk carries an HMAC-SHA-256 tag bound
 * to a session, a message id and a nonce, with replay windows. Owns the C
 * context; non-copyable.
 */
struct SeqAuth
{
    private cwist_seq_auth_context_t* raw;

    @disable this(this);

    /// A context for one session. `replayWindow` bounds the remembered nonces and message ids.
    static SeqAuth create(ref const ubyte[CWIST_SEQ_AUTH_KEY_SIZE] key,
            ref const ubyte[CWIST_SEQ_AUTH_SESSION_ID_SIZE] sessionId, size_t replayWindow = 1024) @trusted
    {
        SeqAuth a;
        a.raw = cwist_seq_auth_context_create(key.ptr, sessionId.ptr, replayWindow);
        if (a.raw is null)
            throw new CwistException("cwist_seq_auth_context_create failed");
        return a;
    }

    ~this() @trusted
    {
        close();
    }

    /// Destroys the context. Calling it again does nothing.
    void close() @trusted
    {
        if (raw !is null)
        {
            cwist_seq_auth_context_destroy(raw);
            raw = null;
        }
    }

    private cwist_seq_auth_context_t* live() @safe
    {
        if (raw is null)
            throw new CwistException("sequence auth context is closed");
        return raw;
    }

    /**
     * Wraps one chunk from `seqSplit`. Every transmission, also a repeat,
     * needs a fresh nonce.
     */
    ubyte[] wrap(ref const ubyte[CWIST_SEQ_AUTH_MESSAGE_ID_SIZE] messageId,
            ref const ubyte[CWIST_SEQ_AUTH_NONCE_SIZE] nonce, scope const(ubyte)[] chunk) @trusted
    {
        ubyte* wire;
        size_t n;
        if (!cwist_seq_auth_wrap(live(), messageId.ptr, nonce.ptr, chunk.ptr, chunk.length, &wire, &n))
            throw new CwistException("cwist_seq_auth_wrap failed");
        scope (exit)
            cwist_free(wire);
        return wire[0 .. n].dup;
    }

    /**
     * Verifies and consumes an envelope. False for a bad tag, a nonce
     * already seen, or a message id marked complete.
     */
    bool unwrap(return scope const(ubyte)[] data, out SeqAuthFragment fragment) @trusted
    {
        auto meta = zeroed!cwist_seq_auth_metadata_t();
        auto chunk = zeroed!cwist_seq_chunk_t();
        if (!cwist_seq_auth_unwrap(live(), data.ptr, data.length, &meta, &chunk))
            return false;
        fragment.messageId = meta.message_id;
        fragment.nonce = meta.nonce;
        fragment.chunk = fromRaw(chunk);
        return true;
    }

    /// Marks a delivered message id so that its fragments are refused from now on.
    void markComplete(ref const ubyte[CWIST_SEQ_AUTH_MESSAGE_ID_SIZE] messageId) @trusted
    {
        cwist_seq_auth_mark_complete(live(), messageId.ptr);
    }
}

unittest
{
    import std.algorithm.mutation : reverse;

    auto message = new ubyte[5000];
    foreach (i, ref b; message)
        b = cast(ubyte)(i * 31);
    auto chunks = seqSplit(message, 1024);
    assert(chunks.length == 5 && chunks[0].length == 1024 + seqHeaderSize);
    SeqChunk first;
    assert(seqParse(chunks[0], first) && first.seq == 1 && first.total == 5 && first.chunkSize == 1024
            && first.payload.length == 1024);
    assert(chunks[0][0 .. seqHeaderSize] == seqHeader(1, 5, 1024, 1024)[]);
    SeqChunk junk;
    assert(!seqParse(cast(const(ubyte)[])[1, 2, 3], junk));
    assert(throws({ seqSplit(message, 0); }));

    auto asm_ = SeqAssembler.create(64 * 1024);
    assert(!asm_.complete && asm_.missing.length == 0 && asm_.data is null);
    reverse(chunks);
    assert(asm_.feed(chunks[0]) && asm_.feed(chunks[0])); // a duplicate is accepted
    assert(asm_.missing == [1, 2, 3, 4]);
    assert(!asm_.feed(cast(const(ubyte)[])[9, 9]));
    foreach (c; chunks[1 .. $ - 1])
        assert(asm_.feed(c));
    assert(!asm_.complete && asm_.missing == [1] && asm_.data is null);
    assert(asm_.feed(first)); // the parsed form
    assert(asm_.complete && asm_.missing.length == 0 && asm_.data == message);
    asm_.reset();
    assert(!asm_.complete);
    auto small = SeqAssembler.create(100);
    assert(!small.feed(chunks[0])); // would exceed the limit
    small.close();
    small.close();
    assert(throws({ small.feed(chunks[0]); }));
    auto plain = SeqAssembler.create();
    foreach (c; seqSplit("abc"))
        assert(plain.feed(c));
    assert(plain.data == cast(const(ubyte)[]) "abc");

    // Authenticated envelope.
    ubyte[CWIST_SEQ_AUTH_KEY_SIZE] key = 7;
    ubyte[CWIST_SEQ_AUTH_SESSION_ID_SIZE] session = 1;
    ubyte[CWIST_SEQ_AUTH_SESSION_ID_SIZE] otherSession = 2;
    auto sender = SeqAuth.create(key, session, 16);
    auto receiver = SeqAuth.create(key, session, 16);
    auto stranger = SeqAuth.create(key, otherSession, 16);
    ubyte[CWIST_SEQ_AUTH_MESSAGE_ID_SIZE] id = seqAuthRandom(CWIST_SEQ_AUTH_MESSAGE_ID_SIZE);
    ubyte[CWIST_SEQ_AUTH_NONCE_SIZE] nonce = seqAuthRandom(CWIST_SEQ_AUTH_NONCE_SIZE);
    assert(seqAuthRandom(0).length == 0);
    auto part = seqSplit("authenticated", 64)[0];
    auto wire = sender.wrap(id, nonce, part);
    assert(wire.length == seqAuthHeaderSize + 13);
    SeqAuthFragment frag;
    assert(!stranger.unwrap(wire, frag));
    auto tampered = wire.dup;
    tampered[$ - 1] ^= 1;
    assert(!receiver.unwrap(tampered, frag));
    assert(receiver.unwrap(wire, frag));
    assert(frag.messageId == id && frag.nonce == nonce && frag.chunk.seq == 1 && frag.chunk.total == 1
            && frag.chunk.payload == cast(const(ubyte)[]) "authenticated");
    assert(!receiver.unwrap(wire, frag)); // replayed nonce
    ubyte[CWIST_SEQ_AUTH_NONCE_SIZE] fresh = seqAuthRandom(CWIST_SEQ_AUTH_NONCE_SIZE);
    auto again = sender.wrap(id, fresh, part);
    receiver.markComplete(id);
    assert(!receiver.unwrap(again, frag)); // the message is done
    assert(throws({ sender.wrap(id, fresh, cast(const(ubyte)[])[1, 2]); }));
    assert(throws({ auto bad = SeqAuth.create(key, session, 0); }));
    sender.close();
    sender.close();
    assert(throws({ sender.wrap(id, fresh, part); }));
}
