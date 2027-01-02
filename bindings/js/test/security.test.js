'use strict';

const assert = require('node:assert/strict');
const { test } = require('node:test');
const { waf, csrf, session, crypto, seqAuth } = require('../lib/security');

test('waf screens payloads, escapes HTML, and manages rules', () => {
  assert.equal(waf.isSafe('hello world'), true);
  assert.equal(waf.isSafe("' OR 1=1 --"), false);
  assert.equal(waf.sanitizeHtml('<script>"a&b\'</script>'),
    '&lt;script&gt;&quot;a&amp;b&#39;&lt;/script&gt;');
  assert.equal(waf.addRule('forbidden_js_test_token'), true);
  assert.equal(waf.isSafe('contains forbidden_js_test_token here'), false);
  waf.setAuditMode(true);
  waf.setAuditMode(false);
  assert.throws(() => waf.addRule(''), TypeError);
  assert.throws(() => waf.setAuditMode('yes'), TypeError);
  assert.throws(() => waf.sanitizeHtml('a\0b'), /NUL/);
});

test('csrf rotates tokens and returns Set-Cookie header', () => {
  const first = csrf.rotateToken({ secret: 'test-secret-0123456789abcdef0123' });
  const second = csrf.rotateToken({ secret: 'test-secret-0123456789abcdef0123' });
  assert.equal(typeof first.token, 'string');
  assert.ok(first.token.includes('.'));
  assert.notEqual(first.token, second.token);
  assert.equal(typeof first.setCookie, 'string');
  assert.ok(first.setCookie.includes('csrf_token='));
});

test('session stores values, commits cookie, reloads, and invalidates', () => {
  const secret = 'session-secret-0123456789abcdef01';
  const s1 = session.create({ secret, name: 'sid', maxAge: 3600 });
  assert.equal(s1.get('user'), null);
  assert.equal(s1.set('user', 'alice'), true);
  assert.equal(s1.get('user'), 'alice');
  const setCookie = s1.commit();
  assert.equal(typeof setCookie, 'string');
  assert.ok(setCookie.startsWith('sid='));
  const cookiePair = setCookie.split(';', 1)[0];
  s1.destroy();

  const s2 = session.create({ secret, name: 'sid', cookie: cookiePair });
  assert.equal(s2.get('user'), 'alice');
  s2.delete('user');
  assert.equal(s2.get('user'), null);
  s2.invalidate();
  const cleared = s2.commit();
  assert.equal(typeof cleared, 'string');
  s2.destroy();
});

test('session manager allocates and resets its arena', () => {
  const mgr = session.createManager(128);
  const o1 = mgr.alloc(16);
  const o2 = mgr.alloc(32);
  assert.equal(o1, 0);
  assert.ok(typeof o2 === 'number' && o2 >= 16);
  assert.equal(mgr.alloc(256), null);
  mgr.reset();
  assert.equal(mgr.alloc(16), 0);
  assert.throws(() => session.createManager(0), RangeError);
});

test('crypto computes siphash24, sha256, and hmacSha256', () => {
  const seed = crypto.generateHashSeed();
  assert.equal(seed.length, 16);
  const h1 = crypto.siphash24('hello', seed);
  const h2 = crypto.siphash24(Buffer.from('hello'), seed);
  assert.equal(typeof h1, 'bigint');
  assert.equal(h1, h2);

  // Known SHA-256 test vector for empty input.
  assert.equal(
    crypto.sha256('').toString('hex'),
    'e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855',
  );
  // RFC 4231 test case 2.
  assert.equal(
    crypto.hmacSha256('Jefe', 'what do ya want for nothing?').toString('hex'),
    '5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843',
  );
  assert.throws(() => crypto.siphash24('x', Buffer.alloc(8)), RangeError);
});

test('seqAuth wraps, unwraps, and rejects replays', () => {
  const key = seqAuth.random(32);
  const sid = seqAuth.random(16);
  const msgId = seqAuth.random(16);
  const nonce = seqAuth.random(12);
  const ctx = seqAuth.createContext(key, sid, 64);
  const chunks = seqAuth.split(Buffer.from('hello sequenced world'), 64);
  assert.equal(chunks.length, 1);

  const wire = ctx.wrap(msgId, nonce, chunks[0]);
  const unwrapped = ctx.unwrap(wire);
  assert.ok(unwrapped);
  assert.equal(unwrapped.seq, 1);
  assert.equal(unwrapped.total, 1);
  assert.equal(unwrapped.payload.toString('utf8'), 'hello sequenced world');
  assert.equal(ctx.unwrap(wire), null); // replay rejected
  ctx.markComplete(msgId);
  const freshNonce = seqAuth.random(12);
  const wire2 = ctx.wrap(msgId, freshNonce, chunks[0]);
  assert.equal(ctx.unwrap(wire2), null); // completed message rejected
  ctx.destroy();
});
