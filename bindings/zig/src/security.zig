//! JWT, sequenced message fragments (plain and authenticated) and
//! SipHash.

const std = @import("std");
const support = @import("support.zig");
const root = @import("cwist.zig");
const json_mod = @import("json.zig");

const c = support.c;
const Error = root.Error;
const z = support.z;
const zOpt = support.zOpt;
const CwistString = support.CwistString;

/// JSON Web Tokens: HS256, ES256 and EdDSA (Ed25519). The functions keep
/// no shared state and may run on any thread.
pub const jwt = struct {
    /// The claims of a verified token. `get` returns values valid as long
    /// as the claims are.
    pub const Claims = struct {
        raw: *c.cwist_jwt_claims,

        pub fn deinit(self: Claims) void {
            c.cwist_jwt_claims_destroy(self.raw);
        }

        /// The value of a string claim; null when the token has none or
        /// the claim is not a string. `json` reads the other types.
        pub fn get(self: Claims, key: [:0]const u8) ?[:0]const u8 {
            if (support.hasNul(key)) return null;
            return support.cString(c.cwist_jwt_claims_get(self.raw, key.ptr));
        }

        /// The whole payload as a JSON object, for claims of any type
        /// ("exp", numbers, booleans, arrays). Borrowed from the claims:
        /// read only, valid until `deinit`; `Value.dupe` keeps a copy.
        pub fn json(self: Claims) ?json_mod.Value {
            return json_mod.Value.fromC(c.cwist_jwt_claims_json(self.raw));
        }

        /// Checks that optional expected `iss`, `aud` and `sub` claims
        /// match. Pass null to skip checking a claim.
        pub fn check(
            self: Claims,
            expected_iss: ?[:0]const u8,
            expected_aud: ?[:0]const u8,
            expected_sub: ?[:0]const u8,
        ) bool {
            const iss = zOpt(expected_iss) catch return false;
            const aud = zOpt(expected_aud) catch return false;
            const sub = zOpt(expected_sub) catch return false;
            return c.cwist_jwt_claims_check(self.raw, iss, aud, sub);
        }
    };

    /// The claims the JWT middleware verified for the current request.
    /// Borrowed: valid inside the handler, on the request's thread.
    pub const RequestClaims = struct {
        raw: *const c.cwist_jwt_claims,

        pub fn get(self: RequestClaims, key: [:0]const u8) ?[:0]const u8 {
            if (support.hasNul(key)) return null;
            return support.cString(c.cwist_jwt_claims_get(self.raw, key.ptr));
        }

        /// The whole payload, as `Claims.json`; valid inside the handler.
        pub fn json(self: RequestClaims) ?json_mod.Value {
            return json_mod.Value.fromC(c.cwist_jwt_claims_json(self.raw));
        }

        /// Checks that optional expected `iss`, `aud` and `sub` claims
        /// match. Pass null to skip checking a claim.
        pub fn check(
            self: RequestClaims,
            expected_iss: ?[:0]const u8,
            expected_aud: ?[:0]const u8,
            expected_sub: ?[:0]const u8,
        ) bool {
            const iss = zOpt(expected_iss) catch return false;
            const aud = zOpt(expected_aud) catch return false;
            const sub = zOpt(expected_sub) catch return false;
            return c.cwist_jwt_claims_check(self.raw, iss, aud, sub);
        }
    };

    /// The claims of a request behind `middleware.jwtAuth`; null when the
    /// request was not authenticated. Also available as
    /// `Request.jwtClaims`.
    pub fn requestClaims(req: root.Request) ?RequestClaims {
        return .{ .raw = c.cwist_mw_jwt_get_claims(req.raw) orelse return null };
    }

    fn takeToken(p: [*c]u8) Error!CwistString {
        return CwistString.take(p) orelse error.Rejected;
    }

    fn takeClaims(p: ?*c.cwist_jwt_claims) Error!Claims {
        return .{ .raw = p orelse return error.Rejected };
    }

    /// Signs `payload_json` with HMAC-SHA256. `exp_seconds` above 0 adds
    /// "iat" and "exp" unless the payload has them (the payload wins); with
    /// 0 the payload must contain "exp". The token is owned by the caller.
    /// An empty secret or a missing "exp" is refused.
    pub fn sign(payload_json: [:0]const u8, secret: [:0]const u8, exp_seconds: u31) Error!CwistString {
        return takeToken(c.cwist_jwt_sign(try z(payload_json), try z(secret), exp_seconds));
    }

    /// Verifies an HS256 token: structure, signature and "exp".
    /// `error.Rejected` for any failure.
    pub fn verify(token: [:0]const u8, secret: [:0]const u8) Error!Claims {
        return takeClaims(c.cwist_jwt_verify(try z(token), try z(secret)));
    }

    /// `verify` that tolerates `leeway_seconds` of clock difference on
    /// "exp" and "nbf".
    pub fn verifyWithLeeway(token: [:0]const u8, secret: [:0]const u8, leeway_seconds: u31) Error!Claims {
        return takeClaims(c.cwist_jwt_verify_with_leeway(try z(token), try z(secret), leeway_seconds));
    }

    /// Signs with ES256. `pem_private_key` is a P-256 key in PEM; `kid`
    /// is written into the header when given.
    pub fn signEs256(payload_json: [:0]const u8, pem_private_key: [:0]const u8, kid: ?[:0]const u8, exp_seconds: u31) Error!CwistString {
        return takeToken(c.cwist_jwt_sign_es256(try z(payload_json), try z(pem_private_key), try zOpt(kid), exp_seconds));
    }

    /// Verifies a token whose header says exactly ES256, against a PEM
    /// public (or private) P-256 key.
    pub fn verifyEs256(token: [:0]const u8, pem_key: [:0]const u8) Error!Claims {
        return takeClaims(c.cwist_jwt_verify_es256(try z(token), try z(pem_key)));
    }

    /// `verifyEs256` that tolerates `leeway_seconds` of clock difference on
    /// "exp" and "nbf".
    pub fn verifyEs256WithLeeway(token: [:0]const u8, pem_key: [:0]const u8, leeway_seconds: u31) Error!Claims {
        return takeClaims(c.cwist_jwt_verify_es256_with_leeway(try z(token), try z(pem_key), leeway_seconds));
    }

    /// Signs with EdDSA; `pem_private_key` is an Ed25519 key in PEM.
    pub fn signEd25519(payload_json: [:0]const u8, pem_private_key: [:0]const u8, kid: ?[:0]const u8, exp_seconds: u31) Error!CwistString {
        return takeToken(c.cwist_jwt_sign_ed25519(try z(payload_json), try z(pem_private_key), try zOpt(kid), exp_seconds));
    }

    /// Verifies a token whose header says exactly EdDSA.
    pub fn verifyEd25519(token: [:0]const u8, pem_key: [:0]const u8) Error!Claims {
        return takeClaims(c.cwist_jwt_verify_ed25519(try z(token), try z(pem_key)));
    }

    /// `verifyEd25519` that tolerates `leeway_seconds` of clock difference
    /// on "exp" and "nbf".
    pub fn verifyEd25519WithLeeway(token: [:0]const u8, pem_key: [:0]const u8, leeway_seconds: u31) Error!Claims {
        return takeClaims(c.cwist_jwt_verify_ed25519_with_leeway(try z(token), try z(pem_key), leeway_seconds));
    }

    /// Signs with RS256; `pem_private_key` is an RSA private key in PEM.
    pub fn signRs256(payload_json: [:0]const u8, pem_private_key: [:0]const u8, exp_seconds: u31) Error!CwistString {
        return takeToken(c.cwist_jwt_sign_rs256(try z(payload_json), try z(pem_private_key), exp_seconds));
    }

    /// Verifies a token whose header says RS256 against a PEM RSA public
    /// (or private) key.
    pub fn verifyRs256(token: [:0]const u8, pem_key: [:0]const u8) Error!Claims {
        return takeClaims(c.cwist_jwt_verify_rs256(try z(token), try z(pem_key)));
    }

    /// A token cut into sequenced chunks that may travel out of order.
    /// `deinit` frees them.
    pub const Chunks = struct {
        raw: [*]c.cwist_jwt_chunk_t,
        len: usize,

        pub fn deinit(self: Chunks) void {
            c.cwist_jwt_chunks_free(self.raw, self.len);
        }

        /// Chunk `index`: the 8-byte sequence header and its part of the
        /// token.
        pub fn get(self: Chunks, index: usize) ?[]const u8 {
            if (index >= self.len) return null;
            const chunk = self.raw[index];
            if (chunk.data == null) return null;
            return chunk.data[0..chunk.len];
        }

        /// Puts the token back together. Owned by the caller.
        pub fn join(self: Chunks) Error!CwistString {
            return takeToken(c.cwist_jwt_join_chunks(self.raw, self.len));
        }

        /// Joins the chunks and verifies the token as `verify` does.
        pub fn verify(self: Chunks, secret: [:0]const u8) Error!Claims {
            return takeClaims(c.cwist_jwt_verify_chunks(self.raw, self.len, try z(secret)));
        }
    };

    fn takeChunks(p: [*c]c.cwist_jwt_chunk_t, count: usize) Error!Chunks {
        if (p == null) return error.Rejected;
        return .{ .raw = p, .len = count };
    }

    /// Cuts `token` into chunks of at most `chunk_payload_size` token
    /// bytes (above 0).
    pub fn split(token: [:0]const u8, chunk_payload_size: u16) Error!Chunks {
        var count: usize = 0;
        return takeChunks(c.cwist_jwt_split_chunks(try z(token), chunk_payload_size, &count), count);
    }

    /// `sign` followed by `split`.
    pub fn signChunks(payload_json: [:0]const u8, secret: [:0]const u8, exp_seconds: u31, chunk_payload_size: u16) Error!Chunks {
        var count: usize = 0;
        return takeChunks(c.cwist_jwt_sign_chunks(try z(payload_json), try z(secret), exp_seconds, chunk_payload_size, &count), count);
    }

    /// The most chunks `joinReceived` and `verifyReceived` accept.
    pub const max_received = 256;

    const Received = struct {
        list: [max_received]c.cwist_jwt_chunk_t = undefined,

        fn init(self: *Received, parts: []const []const u8) Error!void {
            if (parts.len == 0 or parts.len > max_received) return error.BufferTooSmall;
            // The C functions only read the chunk bytes.
            for (parts, 0..) |part, i| self.list[i] = .{ .data = @constCast(part.ptr), .len = part.len };
        }
    };

    /// Joins chunks received from a peer, in any order; duplicates are
    /// dropped. The slices are borrowed for the call.
    pub fn joinReceived(parts: []const []const u8) Error!CwistString {
        var received: Received = .{};
        try received.init(parts);
        return takeToken(c.cwist_jwt_join_chunks(&received.list, parts.len));
    }

    /// Joins chunks received from a peer and verifies the token.
    pub fn verifyReceived(parts: []const []const u8, secret: [:0]const u8) Error!Claims {
        var received: Received = .{};
        try received.init(parts);
        return takeClaims(c.cwist_jwt_verify_chunks(&received.list, parts.len, try z(secret)));
    }
};

/// Sequenced fragments: a message cut into numbered chunks that are put
/// back together in any arrival order. Each chunk starts with an 8-byte
/// header. This layer has no authentication: see `seq_auth`.
pub const seq = struct {
    pub const header_size = c.CWIST_SEQ_HEADER_SIZE;
    pub const default_chunk_payload = c.CWIST_SEQ_DEFAULT_CHUNK_PAYLOAD;

    /// A parsed chunk. `payload` points into the buffer that was parsed.
    pub const Chunk = struct {
        raw: c.cwist_seq_chunk_t,

        /// Parses one chunk; null when `bytes` is not a valid chunk.
        pub fn parse(bytes: []const u8) ?Chunk {
            var raw: c.cwist_seq_chunk_t = undefined;
            if (!c.cwist_seq_chunk_parse(bytes.ptr, bytes.len, &raw)) return null;
            return .{ .raw = raw };
        }

        /// 1-based sequence number.
        pub fn seqNo(self: Chunk) u16 {
            return self.raw.seq;
        }

        pub fn total(self: Chunk) u16 {
            return self.raw.total;
        }

        /// Payload bytes of a full chunk of this message.
        pub fn chunkSize(self: Chunk) u16 {
            return self.raw.chunk_size;
        }

        pub fn payload(self: Chunk) []const u8 {
            if (self.raw.payload == null) return "";
            return self.raw.payload[0..self.raw.payload_len];
        }
    };

    /// Writes a chunk header.
    pub fn buildHeader(seq_no: u16, total: u16, payload_len: u16, chunk_size: u16) [header_size]u8 {
        var out: [header_size]u8 = undefined;
        c.cwist_seq_chunk_build_header(&out, seq_no, total, payload_len, chunk_size);
        return out;
    }

    /// A message cut into chunks. `deinit` frees them.
    pub const Message = struct {
        raw: c.cwist_seq_message_t,

        /// Cuts `bytes` into chunks of at most `chunk_payload_size`
        /// payload bytes (above 0).
        pub fn split(bytes: []const u8, chunk_payload_size: u16) Error!Message {
            var raw: c.cwist_seq_message_t = std.mem.zeroes(c.cwist_seq_message_t);
            if (!c.cwist_seq_split(bytes.ptr, bytes.len, chunk_payload_size, &raw)) return error.Rejected;
            return .{ .raw = raw };
        }

        pub fn deinit(self: *Message) void {
            c.cwist_seq_message_free(&self.raw);
        }

        pub fn count(self: *const Message) usize {
            return self.raw.count;
        }

        /// Chunk `index`, header included.
        pub fn chunk(self: *const Message, index: usize) ?[]const u8 {
            if (index >= self.raw.count or self.raw.chunks == null or self.raw.chunk_lens == null) return null;
            const p = self.raw.chunks[index];
            if (p == null) return null;
            return p[0..self.raw.chunk_lens[index]];
        }
    };

    /// Reorders chunks, drops duplicates and reports what is missing.
    /// Not thread safe.
    pub const Assembler = struct {
        raw: *c.cwist_seq_assembler_t,

        pub fn init() Error!Assembler {
            return .{ .raw = c.cwist_seq_assembler_create() orelse return error.NoMemory };
        }

        /// An assembler that never allocates more than `max_data_len`
        /// bytes for a message and refuses the chunks that lie beyond it.
        /// Use this for data from the network. 0 means the built-in
        /// ceiling, as `init`.
        pub fn initLimited(max_data_len: usize) Error!Assembler {
            return .{ .raw = c.cwist_seq_assembler_create_limited(max_data_len) orelse return error.NoMemory };
        }

        pub fn deinit(self: Assembler) void {
            c.cwist_seq_assembler_destroy(self.raw);
        }

        /// Feeds one chunk; the payload is copied. False when the chunk
        /// does not fit the message being assembled.
        pub fn feed(self: Assembler, chunk: Chunk) bool {
            return c.cwist_seq_assembler_feed(self.raw, &chunk.raw);
        }

        pub fn isComplete(self: Assembler) bool {
            return c.cwist_seq_assembler_is_complete(self.raw);
        }

        /// Writes the missing 1-based sequence numbers to `out` and
        /// returns how many are missing in total, which may exceed
        /// `out.len`.
        pub fn recoveryTargets(self: Assembler, out: []u16) usize {
            return c.cwist_seq_assembler_recovery_targets(self.raw, out.ptr, out.len);
        }

        /// The assembled message once complete; valid until `reset` or
        /// `deinit`.
        pub fn data(self: Assembler) ?[]const u8 {
            var p: [*c]const u8 = null;
            var len: usize = 0;
            if (!c.cwist_seq_assembler_get_data(self.raw, &p, &len)) return null;
            if (p == null) return "";
            return p[0..len];
        }

        /// Makes the assembler ready for a new message.
        pub fn reset(self: Assembler) void {
            c.cwist_seq_assembler_reset(self.raw);
        }
    };
};

/// The authenticated envelope for sequenced chunks: every fragment
/// carries an HMAC-SHA-256 tag bound to a session, and used nonces and
/// completed message ids are refused.
pub const seq_auth = struct {
    pub const key_size = c.CWIST_SEQ_AUTH_KEY_SIZE;
    pub const session_id_size = c.CWIST_SEQ_AUTH_SESSION_ID_SIZE;
    pub const message_id_size = c.CWIST_SEQ_AUTH_MESSAGE_ID_SIZE;
    pub const nonce_size = c.CWIST_SEQ_AUTH_NONCE_SIZE;
    pub const header_size = c.CWIST_SEQ_AUTH_HEADER_SIZE;

    pub const MessageId = [message_id_size]u8;
    pub const Nonce = [nonce_size]u8;

    /// Fills `out` with cryptographically random bytes, for message ids
    /// and nonces.
    pub fn random(out: []u8) Error!void {
        if (!c.cwist_seq_auth_random(out.ptr, out.len)) return error.Rejected;
    }

    /// A verified fragment. `chunk.payload()` points into the bytes given
    /// to `unwrap`.
    pub const Unwrapped = struct {
        message_id: MessageId,
        nonce: Nonce,
        chunk: seq.Chunk,
    };

    /// One side of a session. `wrap` only reads the context; `unwrap` and
    /// `markComplete` change the replay windows and need one thread at a
    /// time.
    pub const Context = struct {
        raw: *c.cwist_seq_auth_context_t,

        /// `replay_window` (above 0) is the number of nonces and of
        /// message ids remembered. The key and session id are copied.
        pub fn init(key: *const [key_size]u8, session_id: *const [session_id_size]u8, replay_window: usize) Error!Context {
            return .{ .raw = c.cwist_seq_auth_context_create(key, session_id, replay_window) orelse return error.Config };
        }

        pub fn deinit(self: Context) void {
            c.cwist_seq_auth_context_destroy(self.raw);
        }

        /// Wraps one chunk from `seq.Message` in the envelope. Use a
        /// fresh nonce for every fragment and every retransmission. The
        /// result is owned by the caller.
        pub fn wrap(self: Context, message_id: *const MessageId, nonce: *const Nonce, chunk: []const u8) Error!support.CwistBytes {
            var out: [*c]u8 = null;
            var out_len: usize = 0;
            const ok = c.cwist_seq_auth_wrap(self.raw, message_id, nonce, chunk.ptr, chunk.len, &out, &out_len);
            const owned = support.CwistBytes.take(out, out_len);
            if (!ok) {
                if (owned) |o| o.deinit();
                return error.Rejected;
            }
            return owned orelse error.Rejected;
        }

        /// Verifies and parses an envelope and records its nonce. Null
        /// for a bad tag, a used nonce, or a message id already marked
        /// complete.
        pub fn unwrap(self: Context, bytes: []const u8) ?Unwrapped {
            var metadata: c.cwist_seq_auth_metadata_t = undefined;
            var chunk: c.cwist_seq_chunk_t = undefined;
            if (!c.cwist_seq_auth_unwrap(self.raw, bytes.ptr, bytes.len, &metadata, &chunk)) return null;
            return .{ .message_id = metadata.message_id, .nonce = metadata.nonce, .chunk = .{ .raw = chunk } };
        }

        /// Refuses any further fragment of `message_id`.
        pub fn markComplete(self: Context, message_id: *const MessageId) void {
            c.cwist_seq_auth_mark_complete(self.raw, message_id);
        }
    };
};

/// SipHash-2-4, the keyed hash CWIST uses for its tables.
pub const siphash = struct {
    pub const Key = [16]u8;

    pub fn hash(bytes: []const u8, key: *const Key) u64 {
        return c.siphash24(bytes.ptr, bytes.len, key);
    }

    /// A random key.
    pub fn generateKey() Key {
        var key: Key = undefined;
        c.cwist_generate_hash_seed(&key);
        return key;
    }
};
