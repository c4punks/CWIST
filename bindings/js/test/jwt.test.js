'use strict';

const assert = require('node:assert/strict');
const crypto = require('node:crypto');
const { test } = require('node:test');
const { jwt } = require('..');

const SECRET = 'a secret for the tests';
const now = () => Math.floor(Date.now() / 1000);

function pem(type, options) {
  const { publicKey, privateKey } = crypto.generateKeyPairSync(type, options);
  return {
    public: publicKey.export({ type: 'spki', format: 'pem' }),
    private: privateKey.export({ type: 'pkcs8', format: 'pem' }),
  };
}

const KEYS = {
  ES256: pem('ec', { namedCurve: 'P-256' }),
  RS256: pem('rsa', { modulusLength: 2048 }),
  EdDSA: pem('ed25519'),
};

const part = (value) => Buffer.from(JSON.stringify(value)).toString('base64url');
const header = (token) => JSON.parse(Buffer.from(token.split('.')[0], 'base64url'));

function hs256(head, payload) {
  const text = `${part(head)}.${part(payload)}`;
  return `${text}.${crypto.createHmac('sha256', SECRET).update(text).digest('base64url')}`;
}

test('HS256: every kind of claim comes back, with iat and exp', () => {
  const payload = { sub: 'caf\u00e9', admin: true, n: 1.5, list: [1, null], nested: { a: 'b' } };
  const claims = jwt.verify(jwt.sign(payload, SECRET, { expiresIn: 60 }), SECRET);
  const { iat, exp, ...rest } = claims;
  assert.deepEqual(rest, payload);
  assert.equal(exp - iat, 60);
  assert.ok(Math.abs(iat - now()) <= 2);
});

test('tokens are compatible with the HMAC of Node, both ways', () => {
  const made = hs256({ alg: 'HS256', typ: 'JWT' }, { sub: 'x', exp: now() + 60 });
  assert.equal(jwt.verify(made, SECRET).sub, 'x');
  const [h, p, signature] = jwt.sign({ sub: 'x' }, SECRET, { expiresIn: 60 }).split('.');
  const expected = crypto.createHmac('sha256', SECRET).update(`${h}.${p}`).digest('base64url');
  assert.equal(signature, expected);
});

test('ES256, RS256 and EdDSA sign with the private and verify with the public key', () => {
  for (const [algorithm, key] of Object.entries(KEYS)) {
    const token = jwt.sign({ sub: 'x' }, key.private, { algorithm, expiresIn: 60 });
    assert.equal(header(token).alg, algorithm);
    assert.equal(jwt.verify(token, key.public, { algorithm }).sub, 'x', algorithm);
    const other = Object.keys(KEYS).find((name) => name !== algorithm);
    assert.equal(jwt.verify(token, KEYS[other].public, { algorithm }), null, algorithm);
    assert.equal(jwt.verify(token, key.public), null, `${algorithm} as HS256`);
  }
  const options = { algorithm: 'ES256', expiresIn: 60, keyId: 'key-1' };
  assert.equal(header(jwt.sign({}, KEYS.ES256.private, options)).kid, 'key-1');
});

test('a public key cannot be used as an HS256 secret for another algorithm', () => {
  const forged = jwt.sign({ sub: 'x' }, KEYS.RS256.public, { expiresIn: 60 });
  assert.equal(jwt.verify(forged, KEYS.RS256.public, { algorithm: 'RS256' }), null);
});

test('invalid tokens give null', () => {
  const token = jwt.sign({ sub: 'x' }, SECRET, { expiresIn: 60 });
  const [h, , s] = token.split('.');
  const exp = now() + 60;
  for (const bad of [
    '', 'x', 'a.b.c', `${token}x`, `${token}\0`, `${h}.${part({ sub: 'y', exp })}.${s}`,
    `${part({ alg: 'none' })}.${part({ sub: 'x', exp })}.`, undefined, null, 7, {},
  ]) {
    assert.equal(jwt.verify(bad, SECRET), null, String(bad));
  }
  assert.equal(jwt.verify(token, 'another secret'), null);
});

test('exp, nbf and leeway', () => {
  const expired = jwt.sign({ exp: now() - 10 }, SECRET);
  assert.equal(jwt.verify(expired, SECRET), null);
  assert.ok(jwt.verify(expired, SECRET, { leeway: 60 }));
  const early = jwt.sign({ nbf: now() + 30 }, SECRET, { expiresIn: 60 });
  assert.equal(jwt.verify(early, SECRET), null);
  assert.ok(jwt.verify(early, SECRET, { leeway: 60 }));
  assert.equal('exp' in jwt.verify(jwt.sign({}, SECRET, { expiresIn: null }), SECRET), false);
});

test('issuer, audience and subject', () => {
  const claims = { iss: 'me', aud: ['web', 'app'], sub: 'x' };
  const token = jwt.sign(claims, SECRET, { expiresIn: 60 });
  assert.ok(jwt.verify(token, SECRET, { issuer: 'me', audience: 'app', subject: 'x' }));
  assert.equal(jwt.verify(token, SECRET, { issuer: 'you' }), null);
  assert.equal(jwt.verify(token, SECRET, { audience: 'other' }), null);
  assert.equal(jwt.verify(token, SECRET, { subject: 'y' }), null);
});

test('arguments are checked', () => {
  const options = { expiresIn: 60 };
  assert.throws(() => jwt.sign({}, SECRET), /expiresIn/);
  assert.throws(() => jwt.sign({}, SECRET, { expiresIn: 0 }), /expiresIn/);
  assert.throws(() => jwt.sign([], SECRET, options), /must be an object/);
  for (const expiresIn of [60, null]) {
    assert.throws(() => jwt.sign({ exp: now() + 9 }, SECRET, { expiresIn }), /not both/);
  }
  for (const bad of ['1', null, NaN, new Date()]) {
    assert.throws(() => jwt.sign({ exp: bad }, SECRET), /exp in the payload/);
    assert.throws(() => jwt.sign({ nbf: bad }, SECRET, options), /nbf in the payload/);
  }
  assert.throws(() => jwt.sign({}, '', options), /key must be/);
  assert.throws(() => jwt.sign({}, 'a\0b', options), /NUL/);
  assert.throws(() => jwt.sign({}, SECRET, { ...options, algorithm: 'none' }), /algorithm/);
  assert.throws(() => jwt.sign({}, SECRET, { ...options, keyId: 'k' }), /keyId/);
  assert.throws(() => jwt.sign({}, 'not a key', { ...options, algorithm: 'ES256' }), /cannot sign/);
  assert.throws(() => jwt.verify('x', ''), /key must be/);
  assert.throws(() => jwt.verify('x', SECRET, { leeway: -1 }), /leeway/);
  assert.throws(() => jwt.verify('x', SECRET, { algorithm: 'RS256', leeway: 1 }), /leeway/);
  assert.throws(() => jwt.verify('x', SECRET, { issuer: '' }), /issuer/);
});
