/**
 * JSON Web Tokens: HS256, ES256 and EdDSA signing and verification, and
 * tokens split into sequenced chunks.
 *
 * The free functions are thread safe. A `JwtClaims` value is not: use it
 * from one thread.
 */
module cwist.jwt;

import cwist.base;
import cwist.c;
import cwist.http : Request;

import std.json : JSONValue;

/**
 * The claims of a verified token. Owns the C object unless it was borrowed
 * from a request (`jwtClaims`). Non-copyable.
 */
struct JwtClaims
{
    private cwist_jwt_claims* raw;
    private bool owned;

    @disable this(this);

    ~this() @trusted
    {
        close();
    }

    /// Releases the claims. Calling it again does nothing.
    void close() @trusted
    {
        if (raw !is null && owned)
            cwist_jwt_claims_destroy(raw);
        raw = null;
    }

    /// True when verification failed, or after `close`.
    bool isNull() const @safe pure nothrow @nogc
    {
        return raw is null;
    }

    /// True when the token verified.
    bool valid() const @safe pure nothrow @nogc
    {
        return raw !is null;
    }

    /**
     * The value of a string claim, or null when the claim is absent or is
     * not a string (see `json` for numbers such as "exp", booleans, arrays
     * and objects). Throws on a failed verification result.
     */
    string get(scope const(char)[] key) @trusted
    {
        if (raw is null)
            throw new CwistException("no JWT claims (verification failed or closed)");
        auto p = cwist_jwt_claims_get(raw, cz(key));
        return p is null ? null : cstr(p).idup;
    }

    /// The whole verified payload, copied: every claim with its JSON type.
    JSONValue json() @trusted
    {
        if (raw is null)
            throw new CwistException("no JWT claims (verification failed or closed)");
        return fromCJson(cwist_jwt_claims_json(raw));
    }

    /// `get` as an index expression.
    string opIndex(scope const(char)[] key) @safe
    {
        return get(key);
    }

    /**
     * Validates standard registered claims ("iss", "aud", "sub"). Any
     * parameter passed as null skips validation for that claim. Throws on
     * a failed verification result or after `close`.
     */
    bool checkClaims(scope const(char)[] expectedIss = null, scope const(char)[] expectedAud = null,
            scope const(char)[] expectedSub = null) @trusted
    {
        if (raw is null)
            throw new CwistException("no JWT claims (verification failed or closed)");
        return cwist_jwt_claims_check(raw, czOpt(expectedIss), czOpt(expectedAud), czOpt(expectedSub));
    }
}

private JwtClaims claims(cwist_jwt_claims* p) @safe
{
    JwtClaims c;
    c.raw = p;
    c.owned = true;
    return c;
}

private long seconds(long value, string what) @safe
{
    import core.stdc.config : c_long;

    if (value < 0 || value > c_long.max)
        throw new CwistException(what ~ " out of range");
    return value;
}

/**
 * Signs `payloadJson` with HMAC-SHA256. With `expSeconds` > 0, "iat" and
 * "exp" are added unless the payload has them (the payload wins). With 0
 * the payload must contain "exp". Throws for an empty secret, a payload that
 * is not a JSON object, or a missing "exp".
 */
string jwtSign(scope const(char)[] payloadJson, scope const(char)[] secret, long expSeconds = 0) @trusted
{
    import core.stdc.config : c_long;

    auto p = cwist_jwt_sign(cz(payloadJson), cz(secret), cast(c_long) seconds(expSeconds, "expiry"));
    if (p is null)
        throw new CwistException("cwist_jwt_sign failed");
    return takeCString(p);
}

/**
 * Verifies an HS256 token (structure, signature, "exp", "nbf"). The result
 * is not `valid` when verification fails. `leewaySeconds` tolerates clock
 * skew.
 */
JwtClaims jwtVerify(scope const(char)[] token, scope const(char)[] secret, long leewaySeconds = 0) @trusted
{
    import core.stdc.config : c_long;

    auto t = cz(token);
    auto s = cz(secret);
    if (leewaySeconds == 0)
        return claims(cwist_jwt_verify(t, s));
    return claims(cwist_jwt_verify_with_leeway(t, s, cast(c_long) seconds(leewaySeconds, "leeway")));
}

/// Signs with ES256; `pemPrivateKey` is a PEM EC P-256 private key, `kid` an optional key id.
string jwtSignEs256(scope const(char)[] payloadJson, scope const(char)[] pemPrivateKey, scope const(char)[] kid = null,
        long expSeconds = 0) @trusted
{
    import core.stdc.config : c_long;

    auto p = cwist_jwt_sign_es256(cz(payloadJson), cz(pemPrivateKey), czOpt(kid), cast(c_long) seconds(expSeconds, "expiry"));
    if (p is null)
        throw new CwistException("cwist_jwt_sign_es256 failed");
    return takeCString(p);
}

/// Verifies an ES256 token against a PEM EC P-256 public (or private) key.
/// `leewaySeconds` tolerates exp/nbf clock skew.
JwtClaims jwtVerifyEs256(scope const(char)[] token, scope const(char)[] pemKey, long leewaySeconds = 0) @trusted
{
    import core.stdc.config : c_long;

    auto t = cz(token);
    auto k = cz(pemKey);
    if (leewaySeconds == 0)
        return claims(cwist_jwt_verify_es256(t, k));
    return claims(cwist_jwt_verify_es256_with_leeway(t, k, cast(c_long) seconds(leewaySeconds, "leeway")));
}

/// Signs with EdDSA; `pemPrivateKey` is a PEM Ed25519 private key.
string jwtSignEd25519(scope const(char)[] payloadJson, scope const(char)[] pemPrivateKey, scope const(char)[] kid = null,
        long expSeconds = 0) @trusted
{
    import core.stdc.config : c_long;

    auto p = cwist_jwt_sign_ed25519(cz(payloadJson), cz(pemPrivateKey), czOpt(kid), cast(c_long) seconds(expSeconds, "expiry"));
    if (p is null)
        throw new CwistException("cwist_jwt_sign_ed25519 failed");
    return takeCString(p);
}

/// Verifies an EdDSA token against a PEM Ed25519 public (or private) key.
/// `leewaySeconds` tolerates exp/nbf clock skew.
JwtClaims jwtVerifyEd25519(scope const(char)[] token, scope const(char)[] pemKey, long leewaySeconds = 0) @trusted
{
    import core.stdc.config : c_long;

    auto t = cz(token);
    auto k = cz(pemKey);
    if (leewaySeconds == 0)
        return claims(cwist_jwt_verify_ed25519(t, k));
    return claims(cwist_jwt_verify_ed25519_with_leeway(t, k, cast(c_long) seconds(leewaySeconds, "leeway")));
}

/// Signs with RS256 (RSASSA-PKCS1-v1_5 using SHA-256); `pemPrivateKey` is a PEM RSA private key.
string jwtSignRs256(scope const(char)[] payloadJson, scope const(char)[] pemPrivateKey, long expSeconds = 0) @trusted
{
    import core.stdc.config : c_long;

    auto p = cwist_jwt_sign_rs256(cz(payloadJson), cz(pemPrivateKey), cast(c_long) seconds(expSeconds, "expiry"));
    if (p is null)
        throw new CwistException("cwist_jwt_sign_rs256 failed");
    return takeCString(p);
}

/// Verifies an RS256 token against a PEM RSA public (or private) key.
JwtClaims jwtVerifyRs256(scope const(char)[] token, scope const(char)[] pemKey) @trusted
{
    return claims(cwist_jwt_verify_rs256(cz(token), cz(pemKey)));
}

/**
 * The claims the JWT middleware stored for `req`. Borrowed: valid only
 * inside the handler behind that middleware, on the thread running it. Not
 * `valid` when the request did not pass the middleware.
 */
JwtClaims jwtClaims(Request req) @trusted
{
    JwtClaims c;
    c.raw = cast(cwist_jwt_claims*) cwist_mw_jwt_get_claims(req.raw);
    c.owned = false;
    return c;
}

private ubyte[][] takeChunks(cwist_jwt_chunk_t* chunks, size_t count, string what) @system
{
    if (chunks is null)
        throw new CwistException(what ~ " failed");
    scope (exit)
        cwist_jwt_chunks_free(chunks, count);
    auto result = new ubyte[][count];
    foreach (i; 0 .. count)
        result[i] = chunks[i].data[0 .. chunks[i].len].dup;
    return result;
}

private cwist_jwt_chunk_t[] rawChunks(const(ubyte[])[] chunks) @system
{
    auto raws = new cwist_jwt_chunk_t[chunks.length];
    foreach (i, c; chunks)
    {
        raws[i].data = cast(ubyte*) c.ptr;
        raws[i].len = c.length;
    }
    return raws;
}

/**
 * Splits a token into chunks of at most `chunkPayloadSize` token bytes,
 * each with an 8 byte sequence header. The chunks may travel in any order.
 */
ubyte[][] jwtSplit(scope const(char)[] token, ushort chunkPayloadSize) @trusted
{
    size_t count;
    auto chunks = cwist_jwt_split_chunks(cz(token), chunkPayloadSize, &count);
    return takeChunks(chunks, count, "cwist_jwt_split_chunks");
}

/// Reassembles a token from all of its chunks, in any order. Throws when chunks are missing or malformed.
string jwtJoin(const(ubyte[])[] chunks) @trusted
{
    auto raws = rawChunks(chunks);
    auto p = cwist_jwt_join_chunks(raws.ptr, raws.length);
    if (p is null)
        throw new CwistException("cwist_jwt_join_chunks failed");
    return takeCString(p);
}

/// `jwtSign` followed by `jwtSplit`.
ubyte[][] jwtSignChunks(scope const(char)[] payloadJson, scope const(char)[] secret, long expSeconds,
        ushort chunkPayloadSize) @trusted
{
    import core.stdc.config : c_long;

    size_t count;
    auto chunks = cwist_jwt_sign_chunks(cz(payloadJson), cz(secret), cast(c_long) seconds(expSeconds, "expiry"),
            chunkPayloadSize, &count);
    return takeChunks(chunks, count, "cwist_jwt_sign_chunks");
}

/// `jwtJoin` followed by `jwtVerify`. Not `valid` when reassembly or verification fails.
JwtClaims jwtVerifyChunks(const(ubyte[])[] chunks, scope const(char)[] secret) @trusted
{
    auto s = cz(secret);
    auto raws = rawChunks(chunks);
    return claims(cwist_jwt_verify_chunks(raws.ptr, raws.length, s));
}

unittest
{
    import std.algorithm.mutation : reverse;
    import std.algorithm.searching : count;

    enum secret = "0123456789abcdef0123456789abcdef";
    const token = jwtSign(`{"iss":"cwist","aud":"api","sub":"42","role":"admin","n":7}`, secret, 60);
    assert(token.count('.') == 2);
    {
        auto c = jwtVerify(token, secret);
        assert(c.valid && !c.isNull && c["sub"] == "42" && c.get("role") == "admin" && c["missing"] is null);
        assert(c.checkClaims("cwist", "api", "42"));
        assert(c.checkClaims(null, null, "42"));
        assert(!c.checkClaims("other", null, null));
        assert(!c.checkClaims(null, "other", null));
        assert(!c.checkClaims(null, null, "other"));
        assert(c["exp"] is null && c["n"] is null); // get reads string claims only
        auto all = c.json;
        assert(all["sub"].str == "42" && all["n"].integer == 7 && all["exp"].integer > all["iat"].integer);
        assert(jwtVerify(jwtSign(`{"roles":["a","b"],"ok":true}`, secret, 60), secret).json["roles"].array.length == 2);
        assert(throws({ c.get("a\0b"); }));
        c.close();
        c.close();
        assert(!c.valid && throws({ c.get("sub"); }) && throws({ c.json; }));
    }
    assert(!jwtVerify(token, "another-secret-another-secret-0000").valid);
    assert(!jwtVerify(token[0 .. $ - 2] ~ "AA", secret).valid);
    assert(!jwtVerify("not.a.token", secret).valid);
    assert(jwtVerify(token, secret, 30).valid);
    assert(throws({ jwtSign(`{"a":1}`, ""); }));
    assert(throws({ jwtSign(`{"a":1}`, secret, -1); }));
    assert(throws({ jwtSign(`{"a":1}`, secret); })); // no "exp" and no lifetime
    assert(throws({ jwtVerify(token, secret, -5); }));
    assert(throws({ jwtVerify("a\0b", secret); }));

    // Expired tokens are refused; leeway accepts them again.
    const old = jwtSign(`{"sub":"1","exp":1000}`, secret);
    assert(!jwtVerify(old, secret).valid);

    // Chunks in any order.
    auto parts = jwtSplit(token, 16);
    assert(parts.length > 1);
    reverse(parts);
    assert(jwtJoin(parts) == token);
    assert(jwtVerifyChunks(parts, secret).valid);
    assert(!jwtVerifyChunks(parts, "another-secret-another-secret-0000").valid);
    assert(throws({ jwtJoin(parts[1 .. $]); }));
    assert(!jwtVerifyChunks(parts[1 .. $], secret).valid);
    assert(throws({ jwtSplit(token, 0); }));
    auto signed = jwtSignChunks(`{"sub":"9"}`, secret, 60, 32);
    auto viaChunks = jwtVerifyChunks(signed, secret);
    assert(viaChunks.valid && viaChunks["sub"] == "9");
    assert(throws({ jwtSignChunks(`{"sub":"9"}`, "", 60, 32); }));
}

unittest
{
    // Asymmetric algorithms, with keys made by the openssl command when it is there.
    import std.file : exists, mkdirRecurse, readText, rmdirRecurse, tempDir;
    import std.path : buildPath;
    import std.process : execute;

    const dir = buildPath(tempDir, "cwist-d-unittest-jwt");
    mkdirRecurse(dir);
    scope (exit)
        rmdirRecurse(dir);
    const ec = buildPath(dir, "ec.pem"), ecPub = buildPath(dir, "ec.pub"), ed = buildPath(dir, "ed.pem"),
        edPub = buildPath(dir, "ed.pub"), rsa = buildPath(dir, "rsa.pem"), rsaPub = buildPath(dir, "rsa.pub");
    bool made;
    try
        made = execute(["openssl", "ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", ec]).status == 0
            && execute(["openssl", "ec", "-in", ec, "-pubout", "-out", ecPub]).status == 0
            && execute(["openssl", "genpkey", "-algorithm", "ed25519", "-out", ed]).status == 0
            && execute(["openssl", "pkey", "-in", ed, "-pubout", "-out", edPub]).status == 0
            && execute(["openssl", "genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:2048", "-out", rsa]).status == 0
            && execute(["openssl", "pkey", "-in", rsa, "-pubout", "-out", rsaPub]).status == 0;
    catch (Exception)
        made = false;
    if (!made)
    {
        // Without keys only the failure paths can run.
        assert(throws({ jwtSignEs256(`{"a":1}`, "not a key"); }));
        assert(throws({ jwtSignEd25519(`{"a":1}`, "not a key"); }));
        assert(throws({ jwtSignRs256(`{"a":1}`, "not a key"); }));
        return;
    }
    const es = jwtSignEs256(`{"sub":"es"}`, readText(ec), "key-1", 60);
    auto c1 = jwtVerifyEs256(es, readText(ecPub));
    assert(c1.valid && c1["sub"] == "es");
    assert(jwtVerifyEs256(es, readText(ecPub), 30).valid);
    assert(!jwtVerifyEs256(es, readText(edPub)).valid);
    assert(!jwtVerify(es, readText(ecPub)).valid); // no algorithm confusion
    const eddsa = jwtSignEd25519(`{"sub":"ed"}`, readText(ed), null, 60);
    auto c2 = jwtVerifyEd25519(eddsa, readText(edPub));
    assert(c2.valid && c2["sub"] == "ed");
    assert(jwtVerifyEd25519(eddsa, readText(edPub), 30).valid);
    assert(!jwtVerifyEd25519(es, readText(edPub)).valid);
    assert(!jwtVerifyEs256(eddsa, readText(ecPub)).valid);
    const rs = jwtSignRs256(`{"sub":"rs"}`, readText(rsa), 60);
    auto c3 = jwtVerifyRs256(rs, readText(rsaPub));
    assert(c3.valid && c3["sub"] == "rs");
    assert(!jwtVerifyRs256(es, readText(rsaPub)).valid);
    assert(throws({ jwtSignEs256(`{"a":1}`, readText(ed)); }));
    assert(throws({ jwtSignEd25519(`{"a":1}`, "not a key"); }));
    assert(throws({ jwtSignRs256(`{"a":1}`, "not a key"); }));
}
