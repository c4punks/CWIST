'use strict';

const assert = require('node:assert/strict');
const { test } = require('node:test');

let native = null;
let dbMod = null;
try {
  native = require('../lib/native');
  dbMod = require('../lib/db');
} catch {
  // Native addon may not be built yet.
}

const hasDbNative = Boolean(native && typeof native.dbOpen === 'function');

test('db module validates arguments', { skip: !dbMod && 'addon not built' }, () => {
  const { Db, DbPool, Postgres, MySql, migrate, nukeDb, cryptOpen, cryptSeal } = dbMod;
  assert.throws(() => new Db(''), /path/);
  assert.throws(() => new DbPool('', 1), /path/);
  assert.throws(() => new DbPool(':memory:', 0), RangeError);
  assert.throws(() => new Postgres(''), /conninfo/);
  assert.throws(() => new MySql(''), /conninfo/);
  assert.throws(() => migrate.up({}, []), /Db/);
  assert.throws(() => migrate.down({}, [], -1), RangeError);
  assert.throws(() => nukeDb.init(''), /path/);
  assert.throws(() => nukeDb.init('/tmp/x.db', -1), RangeError);
  assert.throws(() => cryptSeal(Buffer.alloc(16), Buffer.from('x')), RangeError);
  assert.throws(() => cryptOpen(Buffer.alloc(16), Buffer.from('x')), RangeError);
  assert.throws(() => cryptSeal('not-a-buffer', Buffer.from('x')), TypeError);
});

test('SQLite in-memory exec, params, query, and NULL handling',
  { skip: !hasDbNative && 'db native functions not built' }, () => {
    const { Db } = dbMod;
    const db = Db.open(':memory:');
    try {
      db.exec('CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT, note TEXT)');
      db.exec('INSERT INTO items (name, note) VALUES (?, ?)', ['alpha', 'first']);
      db.exec('INSERT INTO items (name, note) VALUES (?, ?)', ['beta', null]);
      const rows = db.query('SELECT id, name, note FROM items ORDER BY id');
      assert.deepEqual(rows, [
        { id: '1', name: 'alpha', note: 'first' },
        { id: '2', name: 'beta', note: null },
      ]);
      const filtered = db.query('SELECT name FROM items WHERE name = ?', ['beta']);
      assert.deepEqual(filtered, [{ name: 'beta' }]);
      assert.throws(() => db.exec('SELECT 1', 'not-an-array'), TypeError);
      assert.throws(() => db.exec('SELECT ?', ['a\0b']), /NUL/);
    } finally {
      db.close();
    }
    assert.equal(db.closed, true);
    assert.throws(() => db.query('SELECT 1'), /closed/);
    db.close(); // Idempotent.
  });

test('SQLite migrations up, version, and down',
  { skip: !hasDbNative && 'db native functions not built' }, () => {
    const { Db, migrate } = dbMod;
    const db = Db.open(':memory:');
    const migrations = [
      {
        version: 1,
        name: 'create_users',
        upSql: 'CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT);',
        downSql: 'DROP TABLE users;',
      },
      {
        version: 2,
        name: 'add_email',
        upSql: 'ALTER TABLE users ADD COLUMN email TEXT;',
        downSql: 'CREATE TABLE users_old (id INTEGER PRIMARY KEY, name TEXT); DROP TABLE users; ALTER TABLE users_old RENAME TO users;',
      },
    ];
    try {
      assert.equal(migrate.version(db), 0);
      assert.equal(migrate.up(db, migrations), 0);
      assert.equal(migrate.version(db), 2);
      assert.equal(migrate.down(db, migrations, 1), 0);
      assert.equal(migrate.version(db), 1);
      assert.equal(migrate.down(db, migrations, 0), 0);
      assert.equal(migrate.version(db), 0);
    } finally {
      db.close();
    }
  });

test('SQLite dbPool and dbCrypt round-trip',
  { skip: !hasDbNative && 'db native functions not built' }, () => {
    const { DbPool, cryptSeal, cryptOpen } = dbMod;
    const pool = new DbPool(':memory:', 2);
    try {
      pool.exec('CREATE TABLE t (v TEXT)');
      pool.exec('INSERT INTO t (v) VALUES (?)', ['hello']);
      assert.deepEqual(pool.query('SELECT v FROM t WHERE v = ?', ['hello']), [{ v: 'hello' }]);
      const conn = pool.acquire(100);
      assert.ok(conn);
      assert.equal(pool.inUse, 1);
      pool.release(conn);
      assert.equal(pool.inUse, 0);
    } finally {
      pool.destroy();
    }
    pool.destroy(); // Idempotent.

    const key = Buffer.alloc(32, 0x42);
    const plain = Buffer.from('sqlite-test-bytes');
    const sealed = cryptSeal(key, plain);
    assert.ok(sealed.length > plain.length);
    const opened = cryptOpen(key, sealed);
    assert.deepEqual(opened, plain);
    const wrongKey = Buffer.alloc(32, 0x07);
    assert.throws(() => cryptOpen(wrongKey, sealed));
  });
