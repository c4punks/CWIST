'use strict';

const assert = require('node:assert/strict');
const { execFile, spawn } = require('node:child_process');
const { once } = require('node:events');
const http = require('node:http');
const net = require('node:net');
const path = require('node:path');
const { after, before, test } = require('node:test');
const { setTimeout: sleep } = require('node:timers/promises');
const { createApp } = require('..');

const app = createApp();
let port;
let kept;

/** One request on its own connection. */
function request(method, target, { headers = {}, body } = {}) {
  return new Promise((resolve, reject) => {
    const req = http.request({ port, method, path: target, headers, agent: false }, (res) => {
      const chunks = [];
      res.on('data', (c) => chunks.push(c));
      res.on('end', () => {
        const raw = Buffer.concat(chunks);
        resolve({ status: res.statusCode, headers: res.headers, raw, body: raw.toString() });
      });
      res.on('error', reject);
    });
    req.on('error', reject);
    req.end(body);
  });
}

/** Runs a script in a new process that has `cwist` (this package) defined. */
function script(code) {
  const file = JSON.stringify(path.join(__dirname, '..'));
  return ['-e', `const cwist = require(${file});\n${code}`];
}

/** Waits until `child` has printed `pattern`. Fails when it ends without that. */
function printed(child, pattern) {
  return new Promise((resolve, reject) => {
    let out = '';
    child.stdout.on('data', (chunk) => {
      out += chunk;
      const match = pattern.exec(out);
      if (match) resolve(match);
    });
    child.on('close', () => reject(new Error(`no ${pattern} in the output: ${out}`)));
  });
}

before(async () => {
  app.get('/hello', (req, res) => res.send('Hello, World!'));
  app.get('/users/:id/posts/:post', (req, res) => res.json(req.params));
  app.get('/inspect', (req, res) =>
    res.json({
      method: req.method,
      path: req.path,
      version: req.httpVersion,
      tags: req.query.getAll('tag'),
      name: req.query.get('name'),
      agent: req.get('User-Agent'),
      list: req.headers['x-list'],
      body: req.body.length,
    }));
  app.post('/echo', (req, res) => res.set('Content-Type', 'application/x-echo').send(req.body));
  app.post('/json', (req, res) => res.status(201).json({ got: req.json() }));
  for (const method of ['PUT', 'DELETE', 'PATCH']) {
    app.route(method, '/method', (req, res) => res.send(req.method));
  }
  app.get('/later', async (req, res) => {
    await sleep(100);
    res.send('later');
  });
  app.get('/keep', (req, res) => {
    kept = req;
    res.send('kept');
  });
  app.get('/cookies', (req, res) =>
    res.append('Set-Cookie', 'a=1').append('Set-Cookie', 'b=2').set('X-Latin', 'caf\u00e9').send());
  app.get('/throws', () => {
    throw new Error('expected by the test: thrown');
  });
  app.get('/rejects', async () => {
    throw new Error('expected by the test: rejected');
  });
  app.get('/bad-header', (req, res) => res.set('X-Bad', 'a\r\nX-Injected: 1').send('no'));
  app.get('/bytes', (req, res) => res.send(new Uint8Array([0, 255, 10, 13])));
  app.get('/empty', (req, res) => res.status(204).send());
  app.get('/twice', (req, res) => {
    res.send('once');
    assert.throws(() => res.send('again'), /already sent/);
  });
  port = await app.listen(0);
});

after(() => app.close());

test('listen(0) resolves with the bound port', () => {
  assert.ok(port > 0 && port < 65536);
});

test('a string is sent as text', async () => {
  const res = await request('GET', '/hello');
  assert.equal(res.status, 200);
  assert.equal(res.body, 'Hello, World!');
  assert.equal(res.headers['content-type'], 'text/plain; charset=utf-8');
  assert.equal(res.headers['content-length'], '13');
});

test('path parameters', async () => {
  const res = await request('GET', '/users/42/posts/7');
  assert.deepEqual(JSON.parse(res.body), { id: '42', post: '7' });
});

test('request line, query and headers', async () => {
  const res = await request('GET', '/inspect?tag=a&tag=b&name=J%20D', {
    headers: { 'User-Agent': 'cwist-test', 'X-List': ['1', '2'] },
  });
  assert.deepEqual(JSON.parse(res.body), {
    method: 'GET',
    path: '/inspect',
    version: 'HTTP/1.1',
    tags: ['a', 'b'],
    name: 'J D',
    agent: 'cwist-test',
    list: '1, 2',
    body: 0,
  });
});

test('binary bodies survive in both directions', async () => {
  const body = Buffer.from(Array.from({ length: 70000 }, (_, i) => i % 256));
  const res = await request('POST', '/echo', { body });
  assert.equal(res.headers['content-type'], 'application/x-echo');
  assert.ok(res.raw.equals(body));
  assert.deepEqual([...(await request('GET', '/bytes')).raw], [0, 255, 10, 13]);
});

test('JSON in both directions', async () => {
  const res = await request('POST', '/json', { body: '{"a":[1,"\u00e9"]}' });
  assert.equal(res.status, 201);
  assert.equal(res.headers['content-type'], 'application/json');
  assert.deepEqual(JSON.parse(res.body), { got: { a: [1, '\u00e9'] } });
});

test('PUT, DELETE and PATCH routes', async () => {
  for (const method of ['PUT', 'DELETE', 'PATCH']) {
    assert.equal((await request(method, '/method')).body, method);
  }
});

test('HEAD sends the headers of the GET route without its body', async () => {
  const res = await request('HEAD', '/hello');
  assert.equal(res.status, 200);
  assert.equal(res.headers['content-length'], '13');
  assert.equal(res.raw.length, 0);
});

test('unknown paths are answered by CWIST', async () => {
  assert.equal((await request('GET', '/nope')).status, 404);
});

test('slow handlers do not block each other', async () => {
  const start = performance.now();
  const all = await Promise.all(Array.from({ length: 20 }, () => request('GET', '/later')));
  assert.ok(all.every((res) => res.body === 'later'));
  assert.ok(performance.now() - start < 1500, 'the 100 ms handlers ran one after another');
});

test('a request stays readable after its response', async () => {
  await request('GET', '/keep?x=1', { headers: { 'X-Keep': 'yes' } });
  assert.equal(kept.query.get('x'), '1');
  assert.equal(kept.get('x-keep'), 'yes');
});

test('repeated and Latin-1 response headers', async () => {
  const res = await request('GET', '/cookies');
  assert.deepEqual(res.headers['set-cookie'], ['a=1', 'b=2']);
  assert.equal(res.headers['x-latin'], 'caf\u00e9');
});

test('a failing handler answers 500 without the error text', async (t) => {
  const logged = t.mock.method(console, 'error', () => {});
  for (const target of ['/throws', '/rejects', '/bad-header']) {
    const res = await request('GET', target);
    assert.equal(res.status, 500, target);
    assert.equal(res.body, 'Internal Server Error');
    assert.equal(res.headers['x-injected'], undefined);
  }
  assert.equal(logged.mock.callCount(), 3);
});

test('204 has no body, and a second send throws', async () => {
  const empty = await request('GET', '/empty');
  assert.equal(empty.status, 204);
  assert.equal(empty.raw.length, 0);
  assert.equal((await request('GET', '/twice')).body, 'once');
});

test('pipelined requests are answered in order', async () => {
  const socket = net.connect(port, '127.0.0.1');
  const get = (target) => `GET ${target} HTTP/1.1\r\nHost: x\r\n\r\n`;
  socket.write(get('/later') + get('/hello') + get('/users/1/posts/2'));
  let text = '';
  for await (const chunk of socket) {
    text += chunk;
    if (text.includes('"post":"2"')) break;
  }
  const at = ['later', 'Hello, World!', '"post":"2"'].map((s) => text.indexOf(s));
  assert.ok(at[0] > 0 && at[0] < at[1] && at[1] < at[2], text);
});

test('arguments are checked', async () => {
  const other = createApp();
  assert.throws(() => other.get('no-slash', () => {}), /invalid path/);
  assert.throws(() => other.get('/a\0b', () => {}), /invalid path/);
  assert.throws(() => other.get('/x'), /must be a function/);
  assert.throws(() => other.route('BREW', '/x', () => {}), /unsupported method/);
  assert.throws(() => app.get('/late', () => {}), /while the server runs/);
  await assert.rejects(other.listen(70000), /invalid port/);
  await assert.rejects(other.listen(0), /already running/);
  await assert.rejects(app.listen(0), /already listening/);
});

test('a client that never reads does not block other requests', async () => {
  const stuck = net.connect(port, '127.0.0.1');
  await once(stuck, 'connect');
  stuck.pause();
  const big = 'x'.repeat(8 * 1024 * 1024);
  stuck.write(`POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: ${big.length}\r\n\r\n${big}`);
  await sleep(300);
  const start = performance.now();
  assert.equal((await request('GET', '/hello')).body, 'Hello, World!');
  assert.ok(performance.now() - start < 1000);
  stuck.destroy();
});

test('stop, restart, and a port that is taken', async () => {
  const run = await new Promise((resolve) => {
    execFile(process.execPath, script(`
      const net = require('node:net');
      const http = require('node:http');
      const get = (port) => new Promise((resolve, reject) => {
        http.get({ port, agent: false }, (res) => {
          res.setEncoding('utf8').on('data', resolve);
        }).on('error', reject);
      });
      (async () => {
        const app = cwist.createApp().get('/', (req, res) => res.send('up'));
        for (let i = 0; i < 3; i++) {
          const port = await app.listen(0);
          if ((await get(port)) !== 'up') throw 1;
          await app.close();
        }
        const taken = net.createServer().listen(0, async () => {
          await app.listen(taken.address().port).then(
            () => console.log('BOUND'), (e) => console.log(e.message));
          taken.close();
        });
      })();
    `), { timeout: 60000 }, (error, stdout) => resolve({ error, stdout }));
  });
  assert.equal(run.error, null);
  assert.match(run.stdout, /cannot listen on port/);
});

test('a handler that drops its response answers 500 after a collection', async () => {
  const run = await new Promise((resolve) => {
    execFile(process.execPath, ['--expose-gc', ...script(`
      const http = require('node:http');
      const app = cwist.createApp().get('/', () => {});
      app.listen(0).then((port) => {
        const timer = setInterval(gc, 20);
        http.get({ port, agent: false }, async (res) => {
          console.log('STATUS', res.statusCode);
          clearInterval(timer);
          res.resume();
          await app.close();
        });
      });
    `)], { timeout: 30000 }, (error, stdout) => resolve({ error, stdout }));
  });
  assert.equal(run.error, null);
  assert.match(run.stdout, /STATUS 500/);
});

test('process.exit() works while requests are open', async () => {
  const child = execFile(process.execPath, script(`
    const app = cwist.createApp().get('/', () => setTimeout(() => process.exit(7), 50));
    app.listen(0).then((port) => fetch('http://127.0.0.1:' + port).catch(() => {}));
  `), { timeout: 30000 });
  const [code, signal] = await once(child, 'exit');
  assert.deepEqual([code, signal], [7, null]);
});

test('a 405 of onStatus lists the allowed methods', async () => {
  const run = await new Promise((resolve) => {
    execFile(process.execPath, script(`
      const app = cwist.createApp();
      const handler = (req, res) => res.send('ok');
      app.get('/items', handler).put('/items', handler).put('/other', handler);
      app.onStatus(405, (req, res) => {
        if (req.path === '/other') res.set('Allow', 'NONE');
        res.json({ allow: res.get('Allow') });
      });
      app.onStatus(404, (req, res) => res.json({ allow: String(res.get('Allow')) }));
      app.listen(0).then(async (port) => {
        for (const path of ['/items', '/other', '/none']) {
          const res = await fetch('http://127.0.0.1:' + port + path, { method: 'POST' });
          console.log('ALLOW', res.status, res.headers.get('allow'), (await res.json()).allow);
        }
        await app.close();
      });
    `), { timeout: 30000 }, (error, stdout) => resolve({ error, stdout }));
  });
  assert.equal(run.error, null);
  const [items, other, none] = run.stdout.match(/ALLOW .*/g);
  assert.match(items, /^ALLOW 405 (?=.*GET)(?=.*PUT)(.+) \1$/);
  assert.equal(other, 'ALLOW 405 NONE NONE');
  assert.equal(none, 'ALLOW 404 null undefined');
});

test('large bodies do not pile up while JavaScript is busy', async () => {
  const run = await new Promise((resolve) => {
    execFile(process.execPath, script(`
      const { Worker } = require('node:worker_threads');
      const app = cwist.createApp().post('/', (req, res) => res.send(String(req.body.length)));
      app.listen(0).then((port) => {
        const refused = new Int32Array(new SharedArrayBuffer(4));
        const worker = new Worker(\`
          const http = require('node:http');
          const { parentPort, workerData: { port, refused } } = require('node:worker_threads');
          const body = Buffer.alloc(9 << 20);
          const post = () => new Promise((resolve) => {
            http.request({ port, method: 'POST', agent: false }, (res) => {
              if (res.statusCode === 503) {
                Atomics.store(refused, 0, 1);
                Atomics.notify(refused, 0);
              }
              res.resume().on('end', () => resolve(res.statusCode));
            }).on('error', (e) => resolve(e.code)).end(body);
          });
          Promise.all(Array.from({ length: 32 }, post)).then(async (first) =>
            parentPort.postMessage({ first, then: await post() }));
        \`, { eval: true, workerData: { port, refused } });
        worker.on('message', async ({ first, then }) => {
          // Some uploads end with ECONNRESET or EPIPE on a busy macOS, also without a limit.
          const known = [200, 503, 'ECONNRESET', 'EPIPE'].map((s) => first.filter((f) => f === s).length);
          console.log('STATUS', ...known, then, first.join());
          await app.close();
        });
        // Block the JavaScript thread of the server until a request is refused.
        console.log('BLOCKED', Atomics.wait(refused, 0, 0, 15000));
      });
    `), { timeout: 60000 }, (error, stdout) => resolve({ error, stdout }));
  });
  assert.equal(run.error, null);
  assert.match(run.stdout, /BLOCKED (ok|not-equal)/);
  const [ok, refused, reset, pipe, then] = /STATUS (.*)/.exec(run.stdout)[1].split(' ').map(Number);
  assert.ok(ok > 0 && refused > 0 && then === 200, run.stdout);
  assert.equal(ok + refused + reset + pipe, 32, run.stdout);
});

test('SIGTERM stops the server and lets the process end', async () => {
  const child = spawn(process.execPath, script(`
    const app = cwist.createApp().get('/', (req, res) => res.send('up'));
    app.listen(0).then(() => { console.log('READY'); return app.closed; })
      .then(() => console.log('CLOSED'));
  `), { stdio: ['ignore', 'pipe', 'inherit'] });
  let out = '';
  child.stdout.on('data', (chunk) => {
    if (!out.includes('READY') && (out + chunk).includes('READY')) child.kill('SIGTERM');
    out += chunk;
  });
  const [code, signal] = await once(child, 'exit');
  assert.deepEqual([code, signal], [0, null]);
  assert.match(out, /CLOSED/);
});

test('SIGTERM closes the port while JavaScript is busy', async () => {
  const child = spawn(process.execPath, script(`
    const app = cwist.createApp().get('/', (req, res) => res.send('up'));
    app.listen(0, { drainTimeout: 1 }).then((port) => {
      console.log('PORT', port);
      Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, 3000);
      console.log('AWAKE');
    });
  `), { stdio: ['ignore', 'pipe', 'inherit'], timeout: 30000, killSignal: 'SIGKILL' });
  const exit = once(child, 'exit');
  let out = '';
  child.stdout.on('data', (chunk) => (out += chunk));
  const target = Number((await printed(child, /PORT (\d+)\n/))[1]);
  const refused = () => new Promise((resolve) => {
    const socket = net.connect(target, '127.0.0.1', () => resolve(socket.destroy() && false));
    socket.on('error', () => resolve(true));
  });
  assert.equal(await refused(), false);
  child.kill('SIGTERM');
  while (!(await refused())) await sleep(10);
  assert.doesNotMatch(out, /AWAKE/);
  assert.deepEqual(await exit, [0, null]);
});

test('SIGTERM and SIGINT can arrive at the same time', async () => {
  const child = spawn(process.execPath, script(`
    const app = cwist.createApp();
    app.get('/', (req, res) => {
      console.log('READY');
      process.stdin.once('data', () => res.send('up')).resume();
    });
    app.listen(0, { drainTimeout: 60 }).then(async (port) => {
      console.log('GOT', await (await fetch('http://127.0.0.1:' + port)).text());
      await app.closed;
      process.stdin.destroy();
    });
  `), { stdio: ['pipe', 'pipe', 'inherit'], timeout: 30000, killSignal: 'SIGKILL' });
  const exit = once(child, 'exit');
  let out = '';
  child.stdout.on('data', (chunk) => (out += chunk));
  await printed(child, /READY/);
  for (let i = 0; i < 20000; i++) child.kill(i % 2 ? 'SIGTERM' : 'SIGINT');
  child.stdin.write('answer');
  assert.deepEqual(await exit, [0, null]);
  assert.match(out, /GOT up/);
});

test('a server in a worker thread leaves the signals to the main thread', async () => {
  const run = await new Promise((resolve) => {
    execFile(process.execPath, script(`
      const { Worker } = require('node:worker_threads');
      const worker = new Worker(\`
        const { parentPort, workerData } = require('node:worker_threads');
        const app = require(workerData).createApp().get('/', (req, res) => res.send('up'));
        app.listen(0).then((port) => parentPort.postMessage(port));
        parentPort.on('message', () => app.close().then(() => process.exit()));
      \`, { eval: true, workerData: ${JSON.stringify(path.join(__dirname, '..'))} });
      worker.on('message', (port) => {
        process.on('SIGTERM', async () => {
          console.log('SIGTERM', await (await fetch('http://127.0.0.1:' + port)).text());
          worker.postMessage('close');
        });
        process.kill(process.pid, 'SIGTERM');
      });
      worker.on('exit', () => process.exit());
    `), { timeout: 30000, killSignal: 'SIGKILL' }, (error, stdout) => resolve({ error, stdout }));
  });
  assert.equal(run.error, null);
  assert.match(run.stdout, /SIGTERM up/);
});
