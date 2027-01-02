'use strict';

const assert = require('node:assert/strict');
const fs = require('node:fs');
const { test } = require('node:test');
const {
  httpExtra,
  httpsExtra,
  http2FlowControl,
  http3Extra,
  healthzExtra,
  metricsExtra,
  mux,
  middleware,
  reactor,
  ioQueue,
  connRegistry,
  streamReq,
  sockets,
  appExtra,
  multiport,
} = require('../lib/server_extra');

test('httpExtra parses requests, dates, headers, HTML views, and streams', () => {
  const formatted = httpExtra.formatDate(0);
  assert.equal(typeof formatted, 'string');
  assert.ok(formatted.includes('1970'));
  assert.equal(httpExtra.parseDate(formatted), 0);
  assert.equal(httpExtra.stringToMethodLen('GET'), httpExtra.METHODS.GET);
  assert.equal(httpExtra.stringToMethodLen('POST'), httpExtra.METHODS.POST);

  const req = httpExtra.parseRequest(
    'GET /hello?x=1 HTTP/1.1\r\nHost: example.com\r\nHX-Request: true\r\nHX-Target: box\r\n\r\n',
  );
  assert.ok(req);
  assert.equal(req.info().method, httpExtra.METHODS.GET);
  assert.equal(req.header('Host'), 'example.com');
  assert.equal(req.queryParam('x'), '1');
  assert.equal(req.wantsFragment(), true);
  assert.equal(req.fragmentTarget(), 'box');
  assert.equal(req.removeHeader('Host'), 1);
  assert.equal(req.header('Host'), null);

  const res = httpExtra.createResponseInArena(4096);
  res.setStatus(200);
  assert.equal(res.status, 200);
  res.addSecurityHeaders();
  res.addHsts();
  res.setAltSvc('h3=":443"; ma=86400');
  assert.equal(res.setView(req, { tag: 'div', text: 'hi' }, 'main'), true);
  assert.equal(res.addOob(req, { tag: 'span', id: 'badge', text: '1' }), true);
  const wire = res.serialize().toString('utf8');
  assert.ok(wire.includes('200 OK'));
  assert.ok(res.serializeHeaders().includes('Strict-Transport-Security'));
  assert.ok(res.stringify().includes('hx-swap-oob'));

  const res2 = httpExtra.createResponse();
  res2.setStatus(200);
  res2.setBodyPtr(Buffer.from('zero-copy'));
  assert.equal(res2.body().toString('utf8'), 'zero-copy');
  res2.setBodyPtrManaged(Buffer.from('managed'));
  assert.equal(res2.body().toString('utf8'), 'managed');

  assert.equal(res2.streamBegin(), true);
  assert.equal(res2.streamWrite('chunk1'), true);
  assert.equal(res2.streamEnd(), true);

  assert.equal(res2.htmlRedirect(req, '/next'), true);
  assert.equal(res2.header('HX-Redirect'), '/next');

  assert.equal(typeof httpExtra.continuationShedCount(), 'number');
  assert.equal(typeof httpExtra.inflightCount(), 'number');

  res2.destroy();
  res.destroy();
  req.destroy();
});

test('http2FlowControl updates windows and reserves send budget', () => {
  const conn = http2FlowControl.create(65535, 1048576);
  const stream = http2FlowControl.createStream(1, 65535, 1048576);
  conn.updateRtt(5000);
  assert.equal(conn.receive(1000), true);
  assert.equal(stream.receive(1000), true);
  const upd1 = conn.maybeWindowUpdate(10000, true);
  const upd2 = stream.maybeWindowUpdate(conn, 10000, true);
  assert.ok(Buffer.isBuffer(upd1));
  assert.ok(Buffer.isBuffer(upd2));
  assert.equal(conn.addSendWindowChecked(1024), true);
  assert.equal(stream.addSendWindowChecked(1024), true);
  stream.adjustSendWindow(-16);
  const allow = conn.pacingAllowance(stream, 512, 20000);
  assert.equal(typeof allow, 'number');
  assert.equal(conn.reserveSend(stream, 100, 20000), true);
  conn.consume(100);
  stream.consume(100);
  assert.equal(stream.state().streamId, 1);
});

test('httpsExtra reports metrics and http3Extra configures ephemeral context', () => {
  assert.equal(typeof httpsExtra.idleTimeoutMs(), 'number');
  assert.equal(typeof httpsExtra.pendingHandshakes(), 'number');
  const m = httpsExtra.tlsMetrics();
  assert.equal(typeof m.handshakesTotal, 'number');
  assert.equal(typeof m.connectionsActive, 'number');

  const h3 = http3Extra.initContextEphemeral();
  h3.setDatagramEnabled(true);
  h3.setEarlyData(false);
  h3.setPushEnabled(false);
  h3.setHandshakeTimeout(5000);
  h3.setIdleTimeout(10000);
  h3.setNoprogressTimeout(15000);
  h3.setPingPeriod(5000);
  assert.equal(h3.lastCloseError(), null);
  h3.destroy();
});

test('mux dispatches static and grouped routes with middleware', () => {
  const router = mux.createRouter();
  router.handle('GET', '/ping', 'ok');
  router.handleStatic('GET', '/hello', {
    status: 201,
    contentType: 'text/plain',
    body: 'world',
  });
  const group = router.group('/api');
  group.handle('GET', '/health', 'healthz');
  group.handleStatic('GET', '/msg', { body: 'from-group' });
  const rt = router.findRoute('GET', '/hello');
  assert.ok(rt);
  assert.equal(rt.info().path, '/hello');
  const mw = middleware.requestId(null);
  assert.ok(mw);
  rt.use(mw);

  const req = httpExtra.parseRequest('GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n');
  const res = httpExtra.createResponse();
  assert.equal(router.serve(req, res), true);
  assert.equal(res.status, 201);
  assert.equal(res.body().toString('utf8'), 'world');

  res.destroy();
  req.destroy();
  group.destroy();
  router.destroy();
});

test('healthzExtra, metricsExtra, and middleware factories work', () => {
  assert.equal(healthzExtra.registerEx('js_extra_probe', healthzExtra.STATUS.OK, 'fine'), true);
  const run = healthzExtra.run();
  assert.ok(Array.isArray(run.probes));
  const check = healthzExtra.checkKind(healthzExtra.KIND.LIVENESS);
  assert.equal(typeof check.ok, 'boolean');
  assert.equal(typeof check.json, 'string');

  metricsExtra.setLd(0, 1.5);
  metricsExtra.observeLd(0, 2.0);
  const res = httpExtra.createResponse();
  metricsExtra.serveHttp(res);
  assert.ok(res.body().length > 0);
  res.destroy();

  const app = appExtra.create();
  assert.ok(middleware.accessLog(middleware.LOG_FORMAT.JSON));
  assert.ok(middleware.compress(256));
  const compEx = middleware.compressEx(256);
  assert.ok(compEx);
  assert.equal(app.use(compEx), true);
  assert.ok(middleware.cors());
  assert.ok(middleware.corsAllowOrigin('https://example.com'));
  assert.ok(middleware.corsConfig({ origins: ['https://example.com'] }));
  assert.ok(middleware.csrf(app));
  assert.ok(middleware.jwtAuth('test-jwt-secret-0123456789abcdef'));
  assert.ok(middleware.metrics());
  middleware.rateLimitReset();
  assert.ok(middleware.session(app));
  assert.ok(middleware.wafLite());
  app.destroy();
});

test('reactor, ioQueue, connRegistry, streamReq, appExtra, and multiport', async () => {
  const r = reactor.create();
  r.ignoreGlobalShutdown();
  const timer = reactor.createTimer();
  assert.equal(timer.arm(r, 10000), true);
  assert.equal(timer.isArmed(), true);
  assert.equal(r.start(), true);
  assert.equal(r.post(), true);
  const deadline = Date.now() + 2000;
  while (Date.now() < deadline && (r.stats().postCount < 1 || timer.firedCount() < 1)) {
    await new Promise((resolve) => setTimeout(resolve, 10));
  }
  r.stop();
  assert.ok(r.stats().postCount >= 1);
  assert.ok(timer.firedCount() >= 1);
  r.destroy();

  const q = ioQueue.create(16);
  assert.equal(q.start(), true);
  assert.equal(q.submit(), true);
  await new Promise((resolve) => setTimeout(resolve, 20));
  q.stop();
  assert.equal(q.completedCount(), 1);
  q.destroy();

  const tok = connRegistry.track();
  assert.equal(typeof connRegistry.pendingCount(), 'number');
  tok.adopt();
  tok.untrack();
  connRegistry.flush();
  connRegistry.sweepAll();

  const app = appExtra.create();
  app.setAssetPrefix('/static');
  assert.equal(app.addAsset('app.css', 'body{}', 'text/css'), true);
  assert.ok(app.assetUrl('app.css').includes('/static/app.'));
  app.configureBdr({ maxBytes: 1024 * 1024, maxEntryAgeSec: 60, revalidateHits: 10 });
  app.enableMetrics();
  app.enableOpenapi('/openapi.json', { title: 'Test', version: '1.0.0' });
  app.setMaxMemspace(1024 * 1024);
  app.setTlsGroups('X25519:P-256');
  app.usePqcLayer(false);
  assert.equal(app.useDb(':memory:'), true);
  assert.ok(app.getDb());
  assert.equal(app.enableGrpcHealth(), true);
  assert.equal(app.setGrpcHealthStatus('demo.Svc', true), true);
  assert.equal(app.grpcHealthWatchers(), 0);
  assert.equal(app.enableGrpcReflection(), true);

  const req = httpExtra.parseRequest(
    'POST /bind?page=2 HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: 14\r\n\r\n{"name":"bob"}',
  );
  const b1 = req.bindJson([{ key: 'name', type: 'string', required: true }]);
  assert.equal(b1.ok, true);
  assert.equal(b1.data.name, 'bob');
  const b2 = req.bindQuery([{ key: 'page', type: 'int', minVal: 1 }]);
  assert.equal(b2.ok, true);
  assert.equal(b2.data.page, 2);
  req.destroy();

  const sr = streamReq.begin('POST /x HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\n');
  assert.equal(sr.feed('hello'), true);
  assert.equal(sr.end(), true);
  const dispatched = sr.dispatch(app);
  assert.equal(typeof dispatched.status, 'number');
  assert.ok(Buffer.isBuffer(dispatched.data));

  const mp = multiport.createFromArray([8081, 8082]);
  assert.equal(mp.valid, true);
  assert.equal(mp.count, 2);
  assert.deepEqual(mp.ports, [8081, 8082]);

  const sock = sockets.makeIpv4('127.0.0.1', 0, 8);
  try {
    assert.ok(sock.fd >= 0);
    assert.ok(sock.port > 0);
  } finally {
    if (sock.fd >= 0) fs.closeSync(sock.fd);
  }
  app.destroy();
});
