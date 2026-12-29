'use strict';

const assert = require('node:assert/strict');
const { execFile, execFileSync, spawn } = require('node:child_process');
const { once } = require('node:events');
const fs = require('node:fs');
const http2 = require('node:http2');
const https = require('node:https');
const os = require('node:os');
const path = require('node:path');
const { after, before, test } = require('node:test');
const { setTimeout: sleep } = require('node:timers/promises');
const tls = require('node:tls');
const { createApp } = require('..');

const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'cwist-js-tls-'));
const file = (name) => path.join(dir, name);
const BIG = 32 * 1024 * 1024;
const app = createApp();
let port;

/** Writes NAME.crt and NAME.key, self-signed for localhost. */
function certificate(name) {
  execFileSync('openssl', ['req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '2',
    '-subj', `/CN=${name}`, '-keyout', file(`${name}.key`), '-out', file(`${name}.crt`)],
  { stdio: 'ignore' });
}

/** One HTTP/1.1 request over TLS, on its own connection unless `agent` is given. */
function request(target, { method = 'GET', body, agent = false, at = port } = {}) {
  return new Promise((resolve, reject) => {
    const options = { port: at, method, path: target, agent, rejectUnauthorized: false };
    const req = https.request(options, (res) => {
      const cn = res.socket.getPeerCertificate().subject?.CN;
      const chunks = [];
      res.on('data', (c) => chunks.push(c)).on('error', reject);
      res.on('end', () => {
        const raw = Buffer.concat(chunks);
        resolve({ status: res.statusCode, headers: res.headers, raw, body: raw.toString(), cn });
      });
    });
    req.on('error', reject).end(body);
  });
}

/** One request on an HTTP/2 session. */
async function stream(session, target, { method = 'GET', body } = {}) {
  const req = session.request({ ':path': target, ':method': method });
  req.end(body);
  const [headers] = await once(req, 'response');
  const chunks = [];
  for await (const chunk of req) chunks.push(chunk);
  return { status: headers[':status'], headers, raw: Buffer.concat(chunks) };
}

/** Runs a script in a new process that has `cwist` and `dir` defined. */
function script(code) {
  const lib = JSON.stringify(path.join(__dirname, '..'));
  return ['-e', `const cwist = require(${lib});
    const dir = ${JSON.stringify(dir)};\n${code}`];
}

function run(code) {
  return new Promise((resolve) => {
    const options = { timeout: 60000, killSignal: 'SIGKILL' };
    execFile(process.execPath, script(code), options, (error, stdout) =>
      resolve({ error, stdout }));
  });
}

/** Connects and requests `target`, then never reads. */
async function stuckClient(target) {
  const socket = tls.connect({ port, rejectUnauthorized: false });
  await once(socket, 'secureConnect');
  socket.on('error', () => {});
  socket.pause();
  socket.write(`GET ${target} HTTP/1.1\r\nHost: x\r\n\r\n`);
  return socket;
}

before(async () => {
  certificate('first');
  certificate('second');
  app.useHttps(file('first.crt'), file('first.key'), { http2: true });
  app.get('/hello', (req, res) => res.set('X-Test', 'yes').send(`hello over ${req.httpVersion}`));
  app.get('/later', async (req, res) => {
    await sleep(100);
    res.send('later');
  });
  app.get('/throws', () => {
    throw new Error('expected by the test: thrown');
  });
  app.get('/host', (req, res) => res.send(req.get('host')));
  app.get('/big', (req, res) => res.send(Buffer.alloc(BIG, 'x')));
  app.post('/echo', (req, res) => res.send(req.body));
  app.static('/files', dir);
  port = await app.listen(0);
});

after(async () => {
  await app.close();
  fs.rmSync(dir, { recursive: true });
});

test('HTTP/1.1 over TLS', async () => {
  const res = await request('/hello');
  assert.deepEqual([res.status, res.body, res.cn], [200, 'hello over HTTP/1.1', 'first']);
  assert.equal(res.headers['x-test'], 'yes');
  assert.equal((await request('/nope')).status, 404);
  assert.ok((await request('/files/first.crt')).raw.equals(fs.readFileSync(file('first.crt'))));
  const head = await request('/hello', { method: 'HEAD' });
  assert.deepEqual([head.status, head.raw.length], [200, 0]);
});

test('requests on one TLS connection are answered in turn', async () => {
  const agent = new https.Agent({ keepAlive: true, maxSockets: 1 });
  const sockets = new Set();
  agent.on('free', (socket) => sockets.add(socket));
  for (const [target, body] of [['/hello', 'hello over HTTP/1.1'], ['/later', 'later']]) {
    for (let i = 0; i < 5; i++) assert.equal((await request(target, { agent })).body, body);
  }
  assert.equal(sockets.size, 1);
  agent.destroy();
});

test('large bodies over TLS', async () => {
  const body = Buffer.from(Array.from({ length: 700000 }, (_, i) => i % 251));
  assert.ok((await request('/echo', { method: 'POST', body })).raw.equals(body));
  assert.equal((await request('/big')).raw.length, BIG);
});

test('HTTP/2 over TLS', async (t) => {
  const session = http2.connect(`https://localhost:${port}`, { rejectUnauthorized: false });
  t.after(() => session.destroy());
  await once(session, 'connect');
  assert.equal(session.alpnProtocol, 'h2');
  const hello = await stream(session, '/hello');
  assert.deepEqual([hello.status, String(hello.raw)], [200, 'hello over HTTP/2']);
  assert.equal(hello.headers['x-test'], 'yes');
  assert.equal(String((await stream(session, '/host')).raw), `localhost:${port}`);
  const body = Buffer.alloc(300000, 'ab');
  assert.ok((await stream(session, '/echo', { method: 'POST', body })).raw.equals(body));
  t.mock.method(console, 'error', () => {});
  assert.equal((await stream(session, '/throws')).status, 500);

  // Streams of one session do not wait for each other.
  const start = performance.now();
  const all = await Promise.all(Array.from({ length: 20 }, () => stream(session, '/later')));
  assert.ok(all.every((res) => String(res.raw) === 'later'));
  assert.ok(performance.now() - start < 1500, 'the 100 ms handlers ran one after another');
});

test('TLS clients that never read block neither JavaScript nor other clients', async () => {
  const stuck = await Promise.all(Array.from({ length: 12 }, () => stuckClient('/big')));
  await sleep(500);
  const start = performance.now();
  const timer = sleep(10).then(() => performance.now() - start);
  assert.equal((await request('/hello')).body, 'hello over HTTP/1.1');
  assert.ok(performance.now() - start < 2000, 'another client had to wait');
  assert.ok((await timer) < 1000, 'the JavaScript thread was blocked');
  for (const socket of stuck) socket.destroy();
});

test('reloadTls changes the certificate of new connections', async () => {
  const agent = new https.Agent({ keepAlive: true, maxSockets: 1 });
  assert.equal((await request('/hello', { agent })).cn, 'first');
  assert.throws(() => app.reloadTls(file('second.crt'), file('first.key')),
    /cannot use the certificate and key/);
  assert.equal((await request('/hello')).cn, 'first');
  app.reloadTls(file('second.crt'), file('second.key'));
  assert.equal((await request('/hello')).cn, 'second');
  assert.equal((await request('/hello', { agent })).cn, 'first');
  agent.destroy();
});

test('arguments are checked', async () => {
  const other = createApp();
  assert.throws(() => other.reloadTls(file('first.crt'), file('first.key')), /not enabled/);
  assert.throws(() => other.useHttps(file('none.crt'), file('first.key')), /ENOENT/);
  assert.throws(() => other.useHttps(file('first.crt'), file('second.key')),
    /cannot use the certificate and key/);
  assert.throws(() => other.useHttps(file('first.crt'), file('first.key'), { http2: 1 }),
    /must be a boolean/);
  // A failed call leaves the app as it was.
  other.useHttp2().useHttp2();
  assert.throws(() => other.useHttps(file('first.crt'), file('first.key')), /exclude each other/);
  const secure = createApp().useHttps(file('first.crt'), file('first.key'));
  assert.throws(() => secure.useHttp2(), /exclude each other/);
  assert.throws(() => secure.useHttps(file('first.crt'), file('first.key')), /already enabled/);
  await assert.rejects(other.listen(0, { signals: 'no' }), /must be a boolean/);
  for (const drainTimeout of [-1, 1.5, 3601, '5']) {
    await assert.rejects(other.listen(0, { drainTimeout }), /invalid drainTimeout/);
  }
});

test('useHttp2 serves HTTP/2 and HTTP/1.1 without TLS', async () => {
  const { error, stdout } = await run(`
    const http2 = require('node:http2');
    const app = cwist.createApp().useHttp2();
    app.get('/', (req, res) => res.send(req.httpVersion));
    app.listen(0).then(async (port) => {
      console.log('one', await (await fetch('http://127.0.0.1:' + port)).text());
      const session = http2.connect('http://127.0.0.1:' + port);
      const req = session.request({ ':path': '/' });
      for await (const chunk of req) console.log('two', String(chunk));
      session.close();
      await app.close();
      console.log('closed');
    });
  `);
  assert.equal(error, null);
  assert.match(stdout, /one HTTP\/1\.1\n(.*\n)*two HTTP\/2\n(.*\n)*closed/);
});

const TLS = `app.useHttps(dir + '/first.crt', dir + '/first.key', { http2: true });`;
const HTTP1 = `
  https.get({ port, agent: false }, (res) => res.on('data', (c) => console.log('GOT', String(c))))
    .on('error', (e) => console.log('ERROR', e.code));`;
const HTTP2 = `
  const session = http2.connect('https://localhost:' + port).on('error', () => {});
  session.request({ ':path': '/' }).on('data', (c) => console.log('GOT', String(c)))
    .on('error', (e) => console.log('ERROR', e.code));`;
/** Leaves a keep-alive connection open that has no request. */
const IDLE = `
  await new Promise((resolve) => https.get({ port, path: '/quick', agent },
    (res) => res.resume().on('end', resolve)));`;

/**
 * Sends a request whose handler takes 700 ms and stops the server after 200 ms.
 * Prints GOT with the answer or ERROR, and CLOSED with the duration of the stop.
 */
function stopDuringRequest({ setup = TLS, first = '', client, options = '{}',
  stop = 'app.close()' }) {
  return run(`
    process.env.NODE_TLS_REJECT_UNAUTHORIZED = '0';
    const http2 = require('node:http2');
    const https = require('node:https');
    const agent = new https.Agent({ keepAlive: true });
    const app = cwist.createApp();
    ${setup}
    app.get('/quick', (req, res) => res.send('quick'));
    app.get('/', (req, res) => setTimeout(() => res.send('finished'), 700));
    app.listen(0, ${options}).then(async (port) => {
      ${first}
      setTimeout(async () => {
        const start = performance.now();
        ${stop};
        await app.closed;
        console.log('CLOSED', Math.round(performance.now() - start));
        agent.destroy();
      }, 200);
      ${client}
    });
  `);
}

test('close() waits for open requests over TLS', async (t) => {
  for (const [name, client] of [['HTTP/1.1', HTTP1], ['HTTP/2', HTTP2]]) {
    for (const stop of ['app.close()', `process.kill(process.pid, 'SIGTERM')`]) {
      await t.test(`${name}, ${stop}`, async () => {
        const { error, stdout } = await stopDuringRequest({ client, stop });
        assert.equal(error, null);
        assert.match(stdout, /GOT finished\n(.*\n)*CLOSED/);
      });
    }
  }
});

test('an answer is not lost while CWIST drains an idle connection', async () => {
  const { error, stdout } = await stopDuringRequest({
    first: IDLE, client: HTTP1, options: '{ drainTimeout: 1 }',
  });
  assert.equal(error, null);
  assert.match(stdout, /GOT finished\n(.*\n)*CLOSED/);
});

test('a repeated stop does not cut off an answer', async (t) => {
  for (const stop of ['app.close()', `process.kill(process.pid, 'SIGTERM')`]) {
    await t.test(stop, async () => {
      const { error, stdout } = await run(`
        process.env.NODE_TLS_REJECT_UNAUTHORIZED = '0';
        const app = cwist.createApp().useHttps(dir + '/first.crt', dir + '/first.key');
        app.get('/', (req, res) => {
          ${stop};
          setTimeout(() => res.send(Buffer.alloc(${BIG})), 100);
        });
        app.listen(0).then((port) => {
          require('node:https').get({ port, agent: false }, (res) => {
            let size = 0;
            res.on('data', (chunk) => (size += chunk.length));
            res.on('error', () => {}).on('close', () => console.log('GOT', size));
            // The answer is only partly written while the client does not read.
            res.pause();
            const timer = setInterval(() => ${stop}, 1);
            setTimeout(() => {
              clearInterval(timer);
              res.resume();
            }, 300);
          }).on('error', (e) => console.log('ERROR', e.code));
        });
      `);
      assert.equal(error, null);
      assert.match(stdout, new RegExp(`GOT ${BIG}\\n`));
    });
  }
});

test('drainTimeout limits the wait, and a late answer is dropped', async (t) => {
  for (const [name, setup, client] of [
    ['HTTP', '', HTTP1.replace('https.get', `require('node:http').get`)],
    ['HTTPS', TLS, HTTP1],
  ]) {
    await t.test(name, async () => {
      const { error, stdout } = await stopDuringRequest({
        setup, client, options: '{ drainTimeout: 0 }',
      });
      assert.equal(error, null);
      assert.match(stdout, /ERROR/);
      assert.doesNotMatch(stdout, /GOT/);
      assert.ok(Number(/CLOSED (\d+)/.exec(stdout)[1]) < 450, stdout);
    });
  }
});

test('close() ends the connections of requests without an answer', async (t) => {
  for (const [name, setup, module] of [['HTTP', '', 'http'], ['HTTPS', TLS, 'https']]) {
    await t.test(name, async () => {
      const { error, stdout } = await run(`
        process.env.NODE_TLS_REJECT_UNAUTHORIZED = '0';
        const { get, Agent } = require('node:${module}');
        const agent = new Agent({ keepAlive: true });
        const app = cwist.createApp();
        ${setup}
        const open = [];
        app.get('/open', (req, res) => open.push(res));
        app.get('/', (req, res) => res.send('up'));
        const request = (port, path) => new Promise((resolve) => {
          get({ port, path, agent }, (res) => res.on('data', (c) => resolve(String(c))))
            .on('error', (e) => resolve(e.code));
        });
        const wait = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
        (async () => {
          const old = request(await app.listen(0, { drainTimeout: 0 }), '/open');
          while (!open.length) await wait(5);
          await app.close();
          console.log('OLD', await Promise.race([old, wait(1000)]));
          const port = await app.listen(0, { drainTimeout: 0 });
          open[0].send('late');
          console.log('NEW', await request(port, '/'), await Promise.race([old, wait(300)]));
          agent.destroy();
          await app.close();
        })();
      `);
      assert.equal(error, null);
      assert.match(stdout, /OLD ECONNRESET\n(.*\n)*NEW up ECONNRESET\n/);
    });
  }
});

test('close() does not wait for a TLS client that never reads', async () => {
  const { error, stdout } = await run(`
    const tls = require('node:tls');
    const app = cwist.createApp().useHttps(dir + '/first.crt', dir + '/first.key');
    app.get('/', (req, res) => res.send(Buffer.alloc(${BIG})));
    app.listen(0, { drainTimeout: 1 }).then((port) => {
      const socket = tls.connect({ port, rejectUnauthorized: false }, () => {
        socket.pause();
        socket.write('GET / HTTP/1.1\\r\\nHost: x\\r\\n\\r\\n');
        setTimeout(async () => {
          const start = performance.now();
          await app.close();
          console.log('CLOSED', Math.round(performance.now() - start));
          socket.destroy();
        }, 300);
      }).on('error', () => {});
    });
  `);
  assert.equal(error, null);
  assert.ok(Number(/CLOSED (\d+)/.exec(stdout)[1]) < 5000, stdout);
});

test('an HTTPS server can be stopped and started again', async () => {
  const { error, stdout } = await run(`
    process.env.NODE_TLS_REJECT_UNAUTHORIZED = '0';
    const app = cwist.createApp().useHttps(dir + '/first.crt', dir + '/first.key');
    app.get('/', (req, res) => res.send('up'));
    (async () => {
      for (let i = 0; i < 3; i++) {
        const port = await app.listen(0, { drainTimeout: 1 });
        const res = await fetch('https://localhost:' + port, { headers: { connection: 'close' } });
        console.log(await res.text(), i);
        await app.close();
      }
    })();
  `);
  assert.equal(error, null);
  assert.match(stdout, /up 0\n(.*\n)*up 1\n(.*\n)*up 2\n/);
});

test('process.exit() works while TLS requests are open', async () => {
  const child = execFile(process.execPath, script(`
    process.env.NODE_TLS_REJECT_UNAUTHORIZED = '0';
    const app = cwist.createApp().useHttps(dir + '/first.crt', dir + '/first.key');
    app.get('/', () => setTimeout(() => process.exit(7), 50));
    app.listen(0).then((port) => fetch('https://localhost:' + port).catch(() => {}));
  `), { timeout: 30000 });
  assert.deepEqual(await once(child, 'exit'), [7, null]);
});

test('SIGTERM stops the server and also reaches the listeners of the application', async () => {
  const { error, stdout } = await run(`
    const app = cwist.createApp().get('/', (req, res) => res.send('up'));
    const wait = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
    const received = [];
    (async () => {
      await app.listen(0);
      process.on('SIGTERM', () => received.push('during'));
      process.kill(process.pid, 'SIGTERM');
      await Promise.race([app.closed.then(() => received.push('closed')), wait(3000)]);
      // The listener works on without a server, and next to the next one.
      process.kill(process.pid, 'SIGTERM');
      await wait(100);
      await app.listen(0);
      process.kill(process.pid, 'SIGTERM');
      await Promise.race([app.closed.then(() => received.push('closed')), wait(3000)]);
      console.log('RECEIVED', received.join(' '), process.listenerCount('SIGTERM'),
        process.listenerCount('SIGINT'));
      process.exit(0);
    })();
  `);
  assert.equal(error, null);
  assert.match(stdout, /RECEIVED during closed during during closed 1 0\n/);
});

test('signals: false leaves SIGTERM to the application', async () => {
  const child = spawn(process.execPath, script(`
    const app = cwist.createApp().get('/', (req, res) => res.send('up'));
    const listening = app.listen(0, { signals: false });
    process.on('SIGTERM', async () => {
      console.log('SIGTERM', await (await fetch('http://127.0.0.1:' + await listening)).text());
      await app.close();
      console.log('CLOSED');
    });
    listening.then(() => console.log('READY'));
  `), { stdio: ['ignore', 'pipe', 'inherit'], timeout: 30000, killSignal: 'SIGKILL' });
  let out = '';
  child.stdout.on('data', (chunk) => {
    if (!out.includes('READY') && (out + chunk).includes('READY')) child.kill('SIGTERM');
    out += chunk;
  });
  assert.deepEqual(await once(child, 'exit'), [0, null]);
  assert.match(out, /SIGTERM up\n(.*\n)*CLOSED/);
});
