'use strict';

const assert = require('node:assert/strict');
const http = require('node:http');
const { after, before, test } = require('node:test');
const { createApp } = require('..');

const app = createApp();
let port;
let action; // What the handler does with the next response.

function request(cookie) {
  return new Promise((resolve, reject) => {
    const headers = cookie === undefined ? {} : { cookie };
    http.get({ port, headers, agent: false, timeout: 5000 }, (res) => {
      let body = '';
      res.setEncoding('utf8').on('data', (c) => (body += c));
      res.on('end', () => resolve({ status: res.statusCode, set: res.headers['set-cookie'] ?? [], body }));
    }).on('error', reject).on('timeout', function () { this.destroy(new Error('timeout')); });
  });
}

async function setCookies(fn) {
  action = fn;
  const { status, set } = await request();
  assert.equal(status, 200); // An assertion that fails in the handler gives 500.
  return set;
}

before(async () => {
  app.get('/', (req, res) => {
    action?.(res);
    res.json(req.cookies);
  });
  port = await app.listen(0);
});
after(() => app.close());

test('request cookies are decoded, and the first of a name wins', async () => {
  action = undefined;
  const { body } = await request('a=1; b="two words"; c=caf%C3%A9; a=2; empty=; __proto__=x');
  assert.equal(body.includes('"__proto__":"x"'), true);
  const { a, b, c, empty } = JSON.parse(body);
  assert.deepEqual({ a, b, c, empty }, { a: '1', b: 'two words', c: 'caf\u00e9', empty: '' });
  assert.equal((await request()).body, '{}');
});

test('cookies get their attributes, and each has its own header', async () => {
  const set = await setCookies((res) => {
    res.cookie('plain', 'x; y=\u00e9');
    res.cookie('full', 7, {
      path: '/app', domain: 'example.com', maxAge: 60, expires: new Date(0),
      httpOnly: true, secure: true, sameSite: 'None', partitioned: true,
    });
  });
  assert.deepEqual(set, [
    'plain=x%3B%20y%3D%C3%A9; Path=/',
    'full=7; Path=/app; Domain=example.com; Max-Age=60; Expires=Thu, 01 Jan 1970 00:00:00 GMT' +
      '; HttpOnly; Secure; SameSite=None; Partitioned',
  ]);
});

test('a cookie that was set comes back with the same value', async () => {
  const value = '100% "ok"; \u00fc \u{1f36a}, +';
  const [header] = await setCookies((res) => res.cookie('v', value));
  action = undefined;
  assert.equal(JSON.parse((await request(header.split(';')[0])).body).v, value);
});

test('clearCookie', async () => {
  const set = await setCookies((res) => {
    res.clearCookie('a');
    res.clearCookie('__Host-id', { secure: true, httpOnly: true });
    res.clearCookie('part', { secure: true, sameSite: 'None', partitioned: true });
    assert.throws(() => res.clearCookie('part', { partitioned: true }), /invalid name or options/);
  });
  assert.deepEqual(set, [
    'a=; Max-Age=0; Path=/',
    '__Host-id=; Max-Age=0; Path=/; HttpOnly; Secure',
    'part=; Path=/; Expires=Thu, 01 Jan 1970 00:00:00 GMT; Secure; SameSite=None; Partitioned',
  ]);
});

test('invalid cookies throw and add no header', async () => {
  const set = await setCookies((res) => {
    assert.throws(() => res.cookie('bad name', 'x'), /invalid name or options/);
    assert.throws(() => res.cookie('a', 'x\0y'), /NUL/);
    assert.throws(() => res.cookie('a'), /needs a value/);
    assert.throws(() => res.cookie('a', 'x', { path: '/a; Secure' }), /invalid name or options/);
    assert.throws(() => res.cookie('a', 'x', { sameSite: 'None' }), /invalid name or options/);
    assert.throws(() => res.cookie('a', 'x', { sameSite: 'lax' }), /sameSite/);
    assert.throws(() => res.cookie('a', 'x', { partitioned: true }), /invalid name or options/);
    assert.throws(() => res.cookie('a', 'x', { maxAge: 0 }), /maxAge/);
    assert.throws(() => res.cookie('a', 'x', { expires: new Date('no') }), /expires/);
    assert.throws(() => res.cookie('__Host-a', 'x'), /invalid name or options/);
  });
  assert.deepEqual(set, []);
});
