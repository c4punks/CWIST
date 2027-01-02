'use strict';

const assert = require('node:assert/strict');
const fs = require('node:fs');
const http = require('node:http');
const os = require('node:os');
const path = require('node:path');
const { afterEach, test } = require('node:test');
const { createApp, health } = require('..');

let running;
afterEach(() => running?.close());

function listen(app) {
  running = app;
  return app.listen(0);
}

function get(port, pathname) {
  return new Promise((resolve, reject) => {
    http.get({ port, path: pathname, agent: false, timeout: 5000 }, (res) => {
      let body = '';
      res.setEncoding('utf8').on('data', (c) => (body += c));
      res.on('end', () => resolve({ status: res.statusCode, headers: res.headers, body }));
    }).on('error', reject).on('timeout', function () { this.destroy(new Error('timeout')); });
  });
}

test('health reports what was set', async () => {
  const port = await listen(createApp().health());
  const report = async (pathname) => {
    const { status, body } = await get(port, pathname);
    return [status, JSON.parse(body)];
  };
  assert.deepEqual(await report('/healthz'), [200, { status: 'ok', probes: [] }]);
  health.set('database', 'ok');
  health.set('cach\u00e9', 'degraded');
  assert.deepEqual(await report('/ready'), [503, {
    status: 'degraded',
    probes: [{ name: 'database', status: 'ok' }, { name: 'cach\u00e9', status: 'degraded' }],
  }]);
  health.set('database', 'fail');
  assert.equal((await report('/healthz'))[1].status, 'fail');
  assert.deepEqual(await report('/live'), [200, { status: 'alive' }]);
  assert.equal(health.delete('database'), true);
  assert.equal(health.delete('database'), false);
  assert.equal(health.delete('never set'), false);
  health.set('cach\u00e9', 'ok');
  assert.deepEqual(await report('/healthz'),
    [200, { status: 'ok', probes: [{ name: 'cach\u00e9', status: 'ok' }] }]);
  health.delete('cach\u00e9');
});

test('health arguments are checked, and there is room for 16', () => {
  assert.throws(() => health.set('', 'ok'), /name/);
  assert.throws(() => health.set('a\0', 'ok'), /NUL/);
  assert.throws(() => health.set('a', 'bad'), /status/);
  assert.throws(() => health.set('a'), /status/);
  const names = Array.from({ length: 16 }, (_, i) => `check ${i}`);
  for (const name of names) health.set(name, 'ok');
  assert.throws(() => health.set('one more', 'ok'), /16/);
  for (const name of names) assert.equal(health.delete(name), true);
  health.set('one more', 'ok');
  assert.equal(health.delete('one more'), true);
});

test('rateLimit answers 429 once a client has used its requests', async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'cwist-js-limit-'));
  fs.writeFileSync(path.join(dir, 'a.txt'), 'file');
  try {
    let calls = 0;
    const app = createApp().rateLimit(4).health().static('/files', dir);
    app.get('/', (req, res) => res.send(String(++calls)));
    app.onStatus(404, (req, res) => res.send('none'));
    const port = await listen(app);
    const statuses = [];
    for (const pathname of ['/', '/files/a.txt', '/nothing', '/live', '/', '/files/a.txt', '/live']) {
      statuses.push((await get(port, pathname)).status);
    }
    assert.deepEqual(statuses, [200, 200, 404, 200, 429, 429, 429]);
    assert.equal(calls, 1);
    const { headers } = await get(port, '/');
    assert.ok(Number(headers['retry-after']) >= 1 && Number(headers['retry-after']) <= 15);
  } finally {
    fs.rmSync(dir, { recursive: true });
  }
});

test('rateLimit arguments are checked, and there is room for 8', async () => {
  for (const bad of [undefined, 0, -1, 1.5, '5', 2 ** 31]) {
    assert.throws(() => createApp().rateLimit(bad), RangeError);
  }
  const app = createApp();
  for (let i = 0; i < 7; i++) app.rateLimit(1000); // The test above used one.
  assert.throws(() => app.rateLimit(1000), /8 rate limits/);
  await listen(app);
  assert.throws(() => app.health(), /while the server runs/);
  assert.throws(() => app.rateLimit(1), /while the server runs/);
});
