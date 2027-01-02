'use strict';

const assert = require('node:assert/strict');
const { afterEach, test } = require('node:test');
const { Worker } = require('node:worker_threads');
const { HttpClient, multipart, query, proxy } = require('../lib/client');

let worker;
afterEach(async () => {
  proxy.reset();
  if (worker) {
    const w = worker;
    worker = undefined;
    await w.terminate();
  }
});

// HttpClient.request() runs synchronously on the calling JS thread, so the
// local echo server must live on a separate worker thread to avoid deadlocking
// the event loop.
function startEchoServer() {
  const code = `
    const http = require('node:http');
    const { parentPort } = require('node:worker_threads');
    const server = http.createServer((req, res) => {
      const chunks = [];
      req.on('data', (c) => chunks.push(c));
      req.on('end', () => {
        res.writeHead(200, { 'Content-Type': 'text/plain', 'X-Method': req.method });
        res.end(req.method === 'POST' ? Buffer.concat(chunks) : 'ok');
      });
    });
    server.listen(0, '127.0.0.1', () => parentPort.postMessage(server.address().port));
  `;
  return new Promise((resolve, reject) => {
    worker = new Worker(code, { eval: true });
    worker.once('message', resolve);
    worker.once('error', reject);
  });
}

test('HttpClient performs GET and POST requests against a local server', async () => {
  const port = await startEchoServer();

  const client = new HttpClient().setTimeout(5000).setConnectTimeout(2000).setFollowRedirects(true);
  assert.equal(client.setPoolSize(2), true);
  assert.equal(client.getPoolSize(), 2);
  client.enableAltsvc(false);

  const g = client.get(`http://127.0.0.1:${port}/ping`, { headers: { 'X-Test': '1' } });
  assert.equal(g.status, 200);
  assert.equal(g.headers['x-method'], 'GET');
  assert.equal(g.body.toString('utf8'), 'ok');

  const p = client.post(`http://127.0.0.1:${port}/echo`, Buffer.from('payload'));
  assert.equal(p.status, 200);
  assert.equal(p.headers['x-method'], 'POST');
  assert.equal(p.body.toString('utf8'), 'payload');

  client.close();
  assert.throws(() => client.get(`http://127.0.0.1:${port}/ping`), /closed/);
});

test('multipart extracts boundary and parses fields', () => {
  const ct = 'multipart/form-data; boundary=----cwistBoundary';
  const boundary = multipart.extractBoundary(ct);
  assert.equal(boundary, '----cwistBoundary');
  assert.equal(multipart.extractBoundary('application/json'), null);

  const body = [
    '------cwistBoundary',
    'Content-Disposition: form-data; name="title"',
    '',
    'hello',
    '------cwistBoundary',
    'Content-Disposition: form-data; name="file"; filename="a.txt"',
    'Content-Type: text/plain',
    '',
    'abc',
    '------cwistBoundary--',
    '',
  ].join('\r\n');

  const parts = multipart.parse(body, boundary);
  assert.equal(parts.length, 2);
  assert.equal(parts[0].name, 'title');
  assert.equal(parts[0].filename, null);
  assert.equal(parts[0].data.toString('utf8'), 'hello');
  assert.equal(parts[1].name, 'file');
  assert.equal(parts[1].filename, 'a.txt');
  assert.equal(parts[1].contentType, 'text/plain');
  assert.equal(parts[1].data.toString('utf8'), 'abc');
});

test('query parses URL query strings', () => {
  assert.deepEqual(Object.assign({}, query.parse('a=1&b=hello+world')), {
    a: '1',
    b: 'hello world',
  });
  assert.deepEqual(Object.assign({}, query.parse('')), {});
});

test('proxy registers and resets rules', () => {
  assert.equal(
    proxy.route('http://api.example.com:8080', '/api', 'http://127.0.0.1:3000', '/v1'),
    true,
  );
  assert.equal(
    proxy.routeAddUpstream('http://pool.example.com:8080', '/', 'http://127.0.0.1:3001', '/', 2),
    true,
  );
  assert.equal(proxy.portForward(8081, 4000), true);
  assert.equal(proxy.tcpForward(8082, '127.0.0.1', 6379), true);
  assert.equal(proxy.udpForward(8083, '127.0.0.1', 5353), true);
  proxy.reset();
  assert.throws(() => proxy.portForward(70000, 80), RangeError);
});
