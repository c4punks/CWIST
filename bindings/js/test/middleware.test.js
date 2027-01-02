'use strict';

const assert = require('node:assert/strict');
const fs = require('node:fs');
const http = require('node:http');
const os = require('node:os');
const path = require('node:path');
const { after, before, test } = require('node:test');
const { setTimeout: sleep } = require('node:timers/promises');
const { createApp } = require('..');

const app = createApp();
const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'cwist-js-'));
let port;
let handled = 0;
let broken;

function request(target, method = 'GET') {
  return new Promise((resolve, reject) => {
    const req = http.request({ port, method, path: target, agent: false }, (res) => {
      let body = '';
      res.setEncoding('utf8').on('data', (c) => (body += c));
      res.on('end', () => resolve({ status: res.statusCode, headers: res.headers, body }));
    });
    req.on('error', reject).end();
  });
}

before(async () => {
  fs.writeFileSync(path.join(dir, 'hello.txt'), 'from a file');
  fs.writeFileSync(path.join(dir, '.secret'), 'hidden');
  fs.writeFileSync(`${dir}.txt`, 'outside');
  app.use((req, res, next) => {
    res.set('X-Order', 'first');
    next();
  });
  app.use(async (req, res, next) => {
    await sleep(5);
    res.append('X-Order', 'second');
    if (req.query.has('stop')) return res.status(401).send('stopped');
    if (req.query.has('error')) return next(new Error('from next'));
    if (req.query.has('throw')) throw new Error('from middleware');
    if (req.query.has('twice')) next();
    if (req.query.has('late')) setTimeout(next, 20);
    next();
  });
  app.onError((error, req, res) => {
    if (error.message === 'broken handler') throw error;
    res.json({ error: error.message, path: req.path });
  });
  app.onStatus(404, async (req, res) => {
    await sleep(5);
    res.send(`nothing at ${req.path}`);
  });
  app.get('/ok', (req, res) => {
    handled++;
    res.send('ok');
  });
  app.get('/silent', () => {});
  app.get('/fails', async () => {
    throw new Error('from handler');
  });
  app.get('/broken', (req, res) => {
    broken = res;
    throw new Error('broken handler');
  });
  app.static('/files', dir);
  app.static('/cached', dir, { cacheControl: 'public, max-age=60' });
  port = await app.listen(0);
});

after(async () => {
  await app.close();
  fs.rmSync(dir, { recursive: true });
  fs.rmSync(`${dir}.txt`);
});

test('middleware runs in order, before the handler', async () => {
  const res = await request('/ok');
  assert.equal(res.body, 'ok');
  assert.equal(res.headers['x-order'], 'first, second');
});

test('a middleware can answer by itself', async () => {
  const before = handled;
  const res = await request('/ok?stop');
  assert.deepEqual([res.status, res.body, handled], [401, 'stopped', before]);
});

test('onError gets errors from next(), middleware and handlers', async () => {
  for (const [target, message] of [
    ['/ok?error', 'from next'],
    ['/ok?throw', 'from middleware'],
    ['/fails', 'from handler'],
    ['/silent?twice', 'next() was called twice'],
  ]) {
    const res = await request(target);
    assert.equal(res.status, 500, target);
    assert.deepEqual(JSON.parse(res.body), { error: message, path: target.split('?')[0] });
  }
});

test('an error handler that throws still answers 500', async (t) => {
  const logged = t.mock.method(console, 'error', () => {});
  const res = await request('/broken');
  assert.deepEqual([res.status, res.body], [500, 'Internal Server Error']);
  assert.equal(res.headers['x-order'], undefined);
  assert.equal(logged.mock.callCount(), 1);
  assert.deepEqual([broken.sent, broken.statusCode], [true, 500]);
  assert.throws(() => broken.send('again'), /already sent/);
});

test('a second next() after the answer is only logged', async (t) => {
  const logged = t.mock.method(console, 'error', () => {});
  assert.equal((await request('/ok?late')).body, 'ok');
  await sleep(100);
  assert.match(String(logged.mock.calls[0]?.arguments[0]), /next\(\) was called twice/);
});

test('onStatus answers unknown paths, after the middleware', async () => {
  const res = await request('/nope/here');
  assert.deepEqual([res.status, res.body], [404, 'nothing at /nope/here']);
  assert.equal(res.headers['x-order'], 'first, second');
});

test('a status without a handler keeps the answer of CWIST', async () => {
  const res = await request('/ok', 'DELETE');
  assert.equal(res.status, 405);
  assert.equal(res.headers['x-order'], undefined);
});

test('static files', async () => {
  const res = await request('/files/hello.txt');
  assert.deepEqual([res.status, res.body], [200, 'from a file']);
  assert.equal(res.headers['x-order'], undefined);
  const cached = await request('/cached/hello.txt');
  assert.equal(cached.headers['cache-control'], 'public, max-age=60');
  assert.equal((await request('/files/.secret')).status, 404);
  const outside = path.basename(`${dir}.txt`);
  assert.equal((await request(`/files/../${outside}`)).status, 404);
  assert.equal((await request(`/files/%2e%2e%2f${outside}`)).status, 403);
});

test('arguments are checked', () => {
  const other = createApp();
  assert.throws(() => other.use('x'), /must be a function/);
  assert.throws(() => other.onError(), /must be a function/);
  assert.throws(() => other.onStatus(500, () => {}), /use 404 or 405/);
  assert.throws(() => other.static('/x', path.join(dir, 'none')), /ENOENT/);
  assert.throws(() => other.static('/x', path.join(dir, 'hello.txt')), /not a directory/);
  assert.throws(() => other.static('/x', dir, { cacheControl: 'a\nb' }), /invalid character/);
  assert.throws(() => app.static('/late', dir), /while the server runs/);
});
