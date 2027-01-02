'use strict';

const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { test } = require('node:test');
const {
  sstring,
  jsonExtra,
  html,
  css,
  cookieExtra,
  queryMap,
  scheduler,
  testClient,
  bdr,
  compress,
  arena,
  orm,
  otel,
  zod,
  templateExtra,
  jwtExtra,
  nukeExtra,
  log,
  shutdownExtra,
  runtime,
  flash,
  seq,
} = require('../lib/core_extra');

test('sstring supports create, init, borrow, adopt, trim, compare, copy, seek, substr', () => {
  const s = sstring.create();
  assert.equal(s.assign('  hello world  '), true);
  assert.equal(s.trim(), true);
  assert.equal(s.toString(), 'hello world');
  assert.equal(s.compare('hello world'), 0);
  assert.equal(s.getSize(), 11);
  assert.equal(s.seek(6), 'world');
  assert.equal(s.copy(), 'hello world');
  const sub = s.substr(0, 5);
  assert.equal(sub.toString(), 'hello');
  assert.equal(s.appendEscaped('<b>'), true);
  assert.ok(s.toString().includes('&lt;b&gt;'));
  sub.destroy();

  const b = sstring.init();
  assert.equal(b.borrow('borrowed'), true);
  assert.equal(b.toString(), 'borrowed');
  assert.equal(b.adoptLen('adopted'), true);
  assert.equal(b.toString(), 'adopted');
  assert.equal(b.adoptRegion('xxregionyy', 2, 6), true);
  assert.equal(b.toString(), 'region');
  b.destroy();
  s.destroy();
});

test('jsonExtra builds JSON and aligns schemas', () => {
  const jb = jsonExtra.createBuilder();
  jb.beginObject()
    .addString('name', 'cwist')
    .addInt('code', 200)
    .addBool('ok', true)
    .addNull('empty')
    .beginArray('nums');
  assert.equal(jb.addInt64(null, -42n), true);
  assert.equal(jb.addUint64(null, 99n), true);
  assert.equal(jb.addDouble(null, 1.5), true);
  assert.equal(jb.addRaw(null, '{"nested":true}'), true);
  jb.endArray().endObject();
  const parsed = JSON.parse(jb.getRaw());
  assert.equal(parsed.name, 'cwist');
  assert.equal(parsed.nums[0], -42);
  assert.equal(parsed.nums[3].nested, true);
  jb.destroy();

  const aligned = jsonExtra.schemaAlign({ uid: '7' }, [[1, true, 'user_id', 'uid']]);
  assert.equal(typeof aligned.modified, 'number');
  assert.equal(JSON.parse(aligned.json).user_id, 7);
});

test('html builds elements and components safely', () => {
  const parent = html.element('div').setId('main').addClass('box').addAttr('data-k', 'v');
  const child = html.element('span').setText('hi');
  parent.addChild(child);
  const rendered = parent.render();
  assert.ok(rendered.includes('id="main"'));
  assert.ok(rendered.includes('<span>hi</span>'));
  parent.destroy();

  const comp = html.component('card');
  assert.equal(comp.name(), 'card');
  const inst = comp.instantiate({ tag: 'section', className: 'card', text: 'ok' }, []);
  assert.ok(inst.render().includes('class="card"'));
  inst.destroy();
  comp.destroy();
});

test('css generates variables, utilities, bundles, and scopes', () => {
  const cfg = css.configDefaults();
  assert.equal(typeof cfg.roundnessPx, 'number');
  assert.ok(css.generateVariables(cfg).includes(':root'));
  assert.ok(css.generateUtilityClasses(cfg).length > 0);
  assert.ok(css.generateStylesheet(cfg).length > 0);
  assert.equal(css.bundle(['a { color: red; }', 'b { margin: 0; }'], true), 'a{color:red}\nb{margin:0}');

  const scope = css.scope('card');
  const cls = scope.className('btn');
  assert.ok(cls.startsWith('btn-'));
  assert.equal(scope.addRule('btn', 'color: red;'), 0);
  assert.ok(scope.generateStylesheet().includes(cls));
  scope.destroy();
});

test('cookieExtra and queryMap handle encoding, parsing, and arena maps', () => {
  const enc = cookieExtra.encode('a b=c');
  assert.equal(cookieExtra.decode(enc), 'a b=c');
  assert.equal(cookieExtra.get('sid=xyz; theme=dark', 'sid'), 'xyz');
  assert.ok(cookieExtra.set('sid', 'xyz', { httpOnly: true }).includes('sid=xyz'));
  assert.ok(cookieExtra.delete('sid').includes('sid='));

  const qm = queryMap.create().parse('a=1&a=2&b=hello');
  assert.equal(qm.get('b'), 'hello');
  assert.deepEqual(qm.getAll('a'), ['1', '2']);
  qm.delete('b');
  assert.equal(qm.get('b'), null);
  qm.clear();
  qm.destroy();

  const aqm = queryMap.createInArena(0).set('k', 'v');
  assert.equal(aqm.get('k'), 'v');
  aqm.destroy();
});

test('scheduler submits, schedules, cancels, and selects P2C workers', () => {
  const s = scheduler.create(1, 0);
  assert.equal(s.submit(), true);
  assert.equal(s.schedule(60000), true);
  assert.ok(s.pendingCount() >= 1);
  assert.ok(s.cancelPending() >= 1);
  const stats = s.stats();
  assert.equal(typeof stats.executed, 'number');
  s.destroy();

  const idx = scheduler.p2cSelectWorker([10, 0, 5]);
  assert.ok(idx >= 0 && idx < 3);
});

test('testClient routes, requests, cookies, urlFor, and openapi annotate', () => {
  const tc = testClient.create();
  assert.equal(tc.addRoute('GET', '/users/:id', { name: 'user', body: 'ok' }), true);
  assert.equal(tc.addRoute('POST', '/echo', { status: 201, body: 'created' }), true);
  tc.annotateOpenApi('GET', '/users/:id', 'Get user', 'users');
  assert.equal(tc.urlFor('user', { id: '42' }), '/users/42');
  tc.setCookie('s', '1', '/');
  assert.equal(tc.getCookie('s'), '1');
  assert.equal(tc.get('/users/42').status, 200);
  assert.equal(tc.postJson('/echo', { ok: true }).status, 201);
  assert.equal(tc.request('GET', '/users/42', { queryString: 'v=1' }).body, 'ok');
  tc.clearCookies();
  assert.equal(tc.getCookie('s'), null);
  tc.destroy();
});

test('bdr caches, pins, and copies responses', () => {
  const cache = bdr.create().setLimits(1024 * 1024, 60, 0);
  cache.putFixed('GET', '/hello', Buffer.from('world'));
  assert.equal(cache.getPinned('GET', '/hello').toString(), 'world');
  assert.equal(cache.getPinnedCursor('GET', '/hello').toString(), 'world');
  assert.equal(cache.copyGet('GET', '/hello').toString(), 'world');
  cache.destroy();
});

test('compress, arena, otel, runtime, shutdown, log, and flash helpers', () => {
  assert.ok(Array.isArray(compress.availableBackends()));
  compress.unregisterAll();
  assert.equal(typeof compress.registerBuiltin('gzip'), 'boolean');

  const a = arena.create(0);
  const ptr = a.alloc(64);
  assert.equal(typeof ptr, 'bigint');
  assert.equal(a.owns(ptr), true);
  a.destroy();

  assert.equal(otel.setHeader('X-Test', '1'), true);
  assert.equal(otel.setHeader('X-Test', null), true);

  runtime.applyProfile();
  assert.equal(typeof runtime.tcpCorkEnabled(), 'boolean');
  assert.equal(runtime.getClientIpFromFd(0), null);

  log.init();
  shutdownExtra.installHandlers();
  shutdownExtra.restoreHandlers();

  const f = flash.create().set('notice', 'saved');
  assert.equal(f.peek('notice'), 'saved');
  assert.equal(f.get('notice'), 'saved');
  assert.equal(f.get('notice'), null);
  f.set('a', '1');
  assert.deepEqual(f.popAll(), { a: '1' });
  f.destroy();
});

test('orm performs CRUD and typed queries on in-memory SQLite socket', () => {
  orm.immediateCommit(true);
  const db = orm.openSqlite(':memory:').useDialect('SQLITE');
  assert.equal(db.exec('CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT, score REAL)'), true);
  const id = db.insertReturningInt('items', { name: 'alpha', score: 9.5 }, 'id');
  assert.equal(id, 1);
  assert.equal(db.selectOneString('items', 'name', 'id = 1'), 'alpha');
  assert.equal(db.selectOneDouble('items', 'score', 'id = 1'), 9.5);
  assert.equal(db.selectOneI64('items', 'id', 'id = 1'), 1n);
  const typed = db.queryTyped('SELECT id, name FROM items');
  assert.deepEqual(typed.columns, ['id', 'name']);
  assert.equal(typed.rows[0][0], 1n);
  assert.equal(typed.rows[0][1], 'alpha');
  assert.equal(db.update('items', { name: 'beta' }, 'id = 1'), true);
  assert.equal(db.delete('items', 'id = 1'), true);
  db.close();

  const pair = orm.socketpairCloexec();
  assert.equal(pair.length, 2);
});

test('zod, templateExtra, jwtExtra, nukeExtra, and seq helpers work cleanly', () => {
  const zv = zod.validate({ name: 'alice' }, [[0, true, 'name']]);
  assert.equal(zv.valid, true);
  assert.equal(zv.errors.length, 0);

  assert.equal(templateExtra.render('hi {{ name }}', { name: 'cwist' }), 'hi cwist');
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'cwist-js-tpl-'));
  const file = path.join(dir, 't.txt');
  fs.writeFileSync(file, 'ok:{{ v }}');
  try {
    assert.equal(templateExtra.renderFile(file, { v: '1' }), 'ok:1');
  } finally {
    fs.rmSync(dir, { recursive: true });
  }

  const chunks = jwtExtra.signChunks({ sub: 'u1' }, 'secret-key', 60, 16);
  assert.ok(Array.isArray(chunks) && chunks.length > 0);
  const token = jwtExtra.joinChunks(chunks);
  assert.equal(jwtExtra.claimGet(token, 'secret-key', 'sub'), 'u1');
  assert.equal(jwtExtra.verify(token, 'secret-key').sub, 'u1');
  assert.equal(jwtExtra.verifyChunks(chunks, 'secret-key').sub, 'u1');

  assert.equal(typeof nukeExtra.sync(), 'number');
  assert.equal(nukeExtra.serialize(), null);

  const payload = Buffer.from('hello');
  const hdr = seq.buildHeader(1, 1, payload.length, payload.length);
  const frame = Buffer.concat([hdr, payload]);
  assert.equal(seq.parseChunk(frame).seq, 1);
  const asm = seq.createAssembler(1024);
  assert.equal(asm.feed(frame), true);
  assert.equal(asm.isComplete(), true);
  assert.deepEqual(asm.recoveryTargets(), []);
  assert.equal(asm.getData().toString(), 'hello');
  asm.reset();
  assert.equal(asm.isComplete(), false);
  asm.destroy();
});
