'use strict';

const assert = require('node:assert/strict');
const { test } = require('node:test');

let native = null;
let http3Mod = null;
try {
  native = require('../lib/native');
  http3Mod = require('../lib/http3');
} catch {
  // Native addon may not be built yet.
}

const hasHttp3Native = Boolean(native && typeof native.http3ClientCreate === 'function');

test('http3 module validates arguments', { skip: !http3Mod && 'addon not built' }, () => {
  const {
    Http3Client,
    WebTransportClientSession,
    WebTransportClientStream,
    PgPool,
    MySqlPool,
    RedisPubClient,
    RedisPubPool,
    RedisSubscriber,
    NatsSubClient,
    MultipartStream,
    MemoryDb,
    cryptOpenLegacy,
    transferSqliteToSocket,
    dbSync,
    rdbms,
  } = http3Mod;

  assert.throws(() => new WebTransportClientSession(), TypeError);
  assert.throws(() => new WebTransportClientStream(), TypeError);
  assert.throws(() => new PgPool('', 1), /conninfo/);
  assert.throws(() => new PgPool('host=localhost', 0), RangeError);
  assert.throws(() => new MySqlPool('', 1), /conninfo/);
  assert.throws(() => new MySqlPool('host=localhost', 0), RangeError);
  assert.throws(() => new RedisPubClient('', 6379), /host/);
  assert.throws(() => new RedisPubClient('127.0.0.1', 0), RangeError);
  assert.throws(() => new RedisPubPool('127.0.0.1', 6379, 0), RangeError);
  assert.throws(() => RedisSubscriber.subscribe('127.0.0.1', 6379, [], () => {}), TypeError);
  assert.throws(() => RedisSubscriber.psubscribe('127.0.0.1', 6379, ['a'], 'nope'), TypeError);
  assert.throws(() => new NatsSubClient(''), /url/);
  assert.throws(() => new MultipartStream(''), /contentType/);
  assert.throws(() => new MultipartStream('multipart/form-data; boundary=abc', { onPartData: 123 }),
    TypeError);
  assert.throws(() => new MemoryDb(Buffer.alloc(0)), RangeError);
  assert.throws(() => new MemoryDb('not-a-buffer'), TypeError);
  assert.throws(() => cryptOpenLegacy(Buffer.alloc(16), Buffer.from('x')), RangeError);
  assert.throws(() => transferSqliteToSocket(''), /path/);
  assert.throws(() => dbSync.serve({}, Buffer.alloc(32), 9877), TypeError);
  assert.throws(() => dbSync.pull('', 9877, Buffer.alloc(32)), /host/);
  assert.throws(() => dbSync.pull('127.0.0.1', 0, Buffer.alloc(32)), RangeError);
  assert.throws(() => dbSync.pull('127.0.0.1', 9877, Buffer.alloc(8)), RangeError);
  assert.throws(() => rdbms.providerName(-1), RangeError);
  assert.throws(() => rdbms.probePort(0), RangeError);
  assert.ok(typeof Http3Client === 'function');
});

test('Http3Client lifecycle, config, and datagram stats',
  { skip: !hasHttp3Native && 'http3 native functions not built' }, () => {
    const { Http3Client } = http3Mod;
    const client = new Http3Client();
    try {
      assert.equal(client.setServer('127.0.0.1', 4433), 0);
      client.setInsecure(true);
      client.setTimeout(5000);
      client.setConnTimeout(2000);
      client.enable0Rtt(false);
      client.enableDatagrams(true, true);
      client.setMaxRetries(1);
      client.setRetryDelay(100);
      const stats = client.getDatagramStats();
      assert.equal(typeof stats.enqueued, 'number');
      assert.equal(typeof stats.dequeued, 'number');
      assert.equal(typeof stats.droppedFull, 'number');
      assert.equal(typeof stats.droppedAlloc, 'number');
      assert.equal(typeof stats.queueDepth, 'number');
      assert.throws(() => client.setServer('127.0.0.1', 70000), RangeError);
    } finally {
      client.close();
    }
    assert.equal(client.closed, true);
    assert.throws(() => client.getDatagramStats(), /closed/);
    client.close(); // Idempotent.
  });

test('MultipartStream incremental parsing across split chunks',
  { skip: !hasHttp3Native && 'http3 native functions not built' }, () => {
    const { MultipartStream } = http3Mod;
    const parts = [];
    let current = null;
    const stream = new MultipartStream('multipart/form-data; boundary=testbound', {
      onPartBegin(meta) {
        current = { ...meta, chunks: [] };
      },
      onPartData(buf) {
        current.chunks.push(buf);
      },
      onPartEnd() {
        parts.push({
          name: current.name,
          filename: current.filename,
          contentType: current.contentType,
          data: Buffer.concat(current.chunks),
        });
        current = null;
      },
    });
    const body = Buffer.from(
      '--testbound\r\n' +
      'Content-Disposition: form-data; name="field1"\r\n\r\n' +
      'hello world\r\n' +
      '--testbound\r\n' +
      'Content-Disposition: form-data; name="file1"; filename="a.bin"\r\n' +
      'Content-Type: application/octet-stream\r\n\r\n' +
      'A\0B\r\n' +
      '--testbound--\r\n',
      'latin1',
    );
    try {
      for (let i = 0; i < body.length; i += 3) {
        assert.equal(stream.feed(body.subarray(i, i + 3)), 0);
      }
      assert.equal(stream.finish(), 0);
    } finally {
      stream.destroy();
    }
    stream.destroy(); // Idempotent.
    assert.equal(parts.length, 2);
    assert.equal(parts[0].name, 'field1');
    assert.equal(parts[0].filename, null);
    assert.equal(parts[0].data.toString('utf8'), 'hello world');
    assert.equal(parts[1].name, 'file1');
    assert.equal(parts[1].filename, 'a.bin');
    assert.equal(parts[1].contentType, 'application/octet-stream');
    assert.deepEqual(parts[1].data, Buffer.from([0x41, 0x00, 0x42]));
  });

test('rdbms.providerName returns display strings',
  { skip: !hasHttp3Native && 'http3 native functions not built' }, () => {
    const { rdbms } = http3Mod;
    assert.equal(typeof rdbms.providerName(0), 'string');
    assert.equal(rdbms.providerName(1), 'PostgreSQL');
    assert.equal(rdbms.providerName(2), 'MySQL');
  });
