'use strict';

const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { test } = require('node:test');
const { metrics, config, logger, sysInfo, color, graphql, protobuf } = require('../lib/platform');

test('metrics updates counters, gauges, histograms, and renders Prometheus text', () => {
  metrics.reset();
  metrics.inc(metrics.IDS.REQUESTS_TOTAL);
  metrics.add(metrics.IDS.REQUESTS_TOTAL, 4);
  assert.equal(metrics.load(metrics.IDS.REQUESTS_TOTAL), 5000n);
  metrics.set(metrics.IDS.FLOW_WINDOW_HEALTH, 87.5);
  assert.equal(metrics.load(metrics.IDS.FLOW_WINDOW_HEALTH), 87500n);
  metrics.observe(metrics.IDS.REQUEST_DURATION_NS, 12.5);
  const text = metrics.renderPrometheus();
  assert.equal(typeof text, 'string');
  assert.ok(text.includes('# TYPE'));
  assert.throws(() => metrics.add(metrics.IDS.REQUESTS_TOTAL, -1), RangeError);
});

test('config loads files, gets typed values, and sets entries', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'cwist-js-cfg-'));
  const file = path.join(dir, '.env');
  fs.writeFileSync(file, 'PORT=8080 # dev\nDEBUG=true\nNAME="cwist"\n');
  try {
    const cfg = config.create().loadFile(file);
    assert.equal(cfg.get('NAME'), 'cwist');
    assert.equal(cfg.getInt('PORT', 3000), 8080);
    assert.equal(cfg.getInt('MISSING', 3000), 3000);
    assert.equal(cfg.getBool('DEBUG', false), true);
    assert.equal(cfg.getBool('MISSING', false), false);
    cfg.set('EXTRA', 'value');
    assert.equal(cfg.get('EXTRA'), 'value');
    cfg.destroy();
  } finally {
    fs.rmSync(dir, { recursive: true });
  }
});

test('logger configures levels and controls async writer', () => {
  const log = logger.create('test').setLevel('error').setColors(false);
  log.debug('suppressed');
  assert.equal(logger.asyncStart(0), true);
  assert.equal(logger.asyncActive(), true);
  logger.asyncFlush();
  logger.asyncStop();
  assert.equal(logger.asyncActive(), false);
  log.destroy();
  assert.throws(() => log.setLevel('verbose'), TypeError);
});

test('sysInfo reports RAM and monotonic clock', () => {
  const ram = sysInfo.getAvailableRam();
  assert.equal(typeof ram, 'number');
  assert.ok(ram >= 0);
  assert.equal(sysInfo.isRamCritical(0), false);
  const t1 = sysInfo.fastMonotonicSec();
  const t2 = sysInfo.fastMonotonicSec();
  assert.equal(typeof t1, 'number');
  assert.ok(t2 >= t1);
});

test('color converts between hex, RGB, and HSL and minifies CSS', () => {
  const rgb = color.hexToRgb('#FF0000');
  assert.deepEqual(rgb, { r: 255, g: 0, b: 0 });
  assert.equal(color.rgbToHex(rgb.r, rgb.g, rgb.b).toUpperCase(), '#FF0000');
  const hsl = color.rgbToHsl(255, 0, 0);
  assert.deepEqual(color.hslToRgb(hsl.h, hsl.s, hsl.l), { r: 255, g: 0, b: 0 });
  assert.equal(color.minifyCss('a { color: red; /* note */ }'), 'a{color:red}');
  assert.throws(() => color.rgbToHex(256, 0, 0), RangeError);
});

test('graphql executes queries and mutations', () => {
  const schema = graphql.createSchema();
  assert.equal(schema.addQuery('hello', 'world'), true);
  assert.equal(schema.addMutation('ping', { ok: true }), true);
  const raw = schema.execute({ query: '{ hello }' });
  assert.equal(typeof raw, 'string');
  const parsed = JSON.parse(raw);
  assert.equal(parsed.data.hello, 'world');
  schema.destroy();

  const quick = JSON.parse(graphql.execute({ query: '{ answer }' }, { queries: { answer: 42 } }));
  assert.equal(quick.data.answer, 42);
});

test('protobuf zigzag encodes and decodes 64-bit signed integers', () => {
  assert.equal(protobuf.zigzagEncode(0), 0n);
  assert.equal(protobuf.zigzagEncode(-1), 1n);
  assert.equal(protobuf.zigzagEncode(1), 2n);
  assert.equal(protobuf.zigzagDecode(1n), -1n);
  assert.equal(protobuf.zigzagDecode(2n), 1n);
});
