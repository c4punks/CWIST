'use strict';

const native = require('./native');

const HANDLE = Symbol('cwist.db.handle');
const FROM_NATIVE = Symbol('cwist.db.fromNative');
const MAX_INT32 = 2 ** 31 - 1;

function nonEmpty(what, value) {
  if (typeof value !== 'string' || value === '') {
    throw new TypeError(`${what} must be a non-empty string`);
  }
  return value;
}

function checkInt(what, value, min, max = MAX_INT32) {
  if (!Number.isInteger(value) || value < min || value > max) {
    throw new RangeError(`${what} must be an integer between ${min} and ${max}`);
  }
  return value;
}

function normalizeParams(params) {
  if (params === undefined) return [];
  if (!Array.isArray(params)) throw new TypeError('params must be an array');
  return params.map((value) => (value === null || value === undefined ? null : String(value)));
}

function toBuffer(what, value) {
  if (Buffer.isBuffer(value)) return value;
  if (value instanceof Uint8Array) {
    return Buffer.from(value.buffer, value.byteOffset, value.byteLength);
  }
  throw new TypeError(`${what} must be a Buffer or Uint8Array`);
}

function normalizeMigrations(migrations) {
  if (!Array.isArray(migrations)) throw new TypeError('migrations must be an array');
  return migrations.map((m, index) => {
    if (!m || typeof m !== 'object' || Array.isArray(m)) {
      throw new TypeError(`migration at index ${index} must be an object`);
    }
    const version = checkInt(`migration[${index}].version`, m.version, 1);
    const name = nonEmpty(`migration[${index}].name`, m.name);
    const upSql = nonEmpty(`migration[${index}].upSql`, m.upSql);
    const downSql = m.downSql === undefined || m.downSql === null ? null : m.downSql;
    if (downSql !== null && typeof downSql !== 'string') {
      throw new TypeError(`migration[${index}].downSql must be a string or null`);
    }
    return [version, name, upSql, downSql];
  });
}

function requireDbHandle(db) {
  if (!(db instanceof Db)) throw new TypeError('db must be a Db instance');
  if (db.closed) throw new Error('the database handle is closed');
  return db[HANDLE];
}

/** SQLite database handle. */
class Db {
  #handle;
  #pooled;
  #closed = false;

  constructor(pathOrToken = ':memory:', handle, pooled = false) {
    if (pathOrToken === FROM_NATIVE) {
      this.#handle = handle;
      this.#pooled = pooled;
    } else {
      nonEmpty('path', pathOrToken);
      this.#handle = native.dbOpen(pathOrToken);
      this.#pooled = false;
    }
  }

  static open(path = ':memory:') {
    return new Db(path);
  }

  get [HANDLE]() {
    return this.#handle;
  }

  get closed() {
    return this.#closed;
  }

  exec(sql, params) {
    nonEmpty('sql', sql);
    if (this.#closed) throw new Error('the database handle is closed');
    if (params === undefined) {
      native.dbExec(this.#handle, sql);
    } else {
      native.dbExecParams(this.#handle, sql, normalizeParams(params));
    }
  }

  query(sql, params) {
    nonEmpty('sql', sql);
    if (this.#closed) throw new Error('the database handle is closed');
    const json = params === undefined
      ? native.dbQuery(this.#handle, sql)
      : native.dbQueryParams(this.#handle, sql, normalizeParams(params));
    return JSON.parse(json);
  }

  close() {
    if (this.#closed) return;
    this.#closed = true;
    if (this.#pooled) {
      native.dbPoolRelease(this.#handle);
    } else {
      native.dbClose(this.#handle);
    }
    this.#handle = undefined;
  }
}

/** SQLite connection pool. */
class DbPool {
  #handle;
  #closed = false;

  constructor(path, maxConns = 4) {
    nonEmpty('path', path);
    checkInt('maxConns', maxConns, 1);
    this.#handle = native.dbPoolCreate(path, maxConns);
  }

  get closed() {
    return this.#closed;
  }

  get inUse() {
    return this.#closed ? 0 : native.dbPoolInUse(this.#handle);
  }

  acquire(timeoutMs = -1) {
    if (this.#closed) throw new Error('the database pool is closed');
    checkInt('timeoutMs', timeoutMs, -1);
    const conn = native.dbPoolAcquire(this.#handle, timeoutMs);
    return conn === null ? null : new Db(FROM_NATIVE, conn, true);
  }

  release(conn) {
    if (!(conn instanceof Db)) throw new TypeError('conn must be a Db instance');
    conn.close();
  }

  exec(sql, params) {
    nonEmpty('sql', sql);
    if (this.#closed) throw new Error('the database pool is closed');
    if (params === undefined) {
      native.dbPoolExec(this.#handle, sql);
    } else {
      native.dbPoolExecParams(this.#handle, sql, normalizeParams(params));
    }
  }

  query(sql, params) {
    nonEmpty('sql', sql);
    if (this.#closed) throw new Error('the database pool is closed');
    const json = params === undefined
      ? native.dbPoolQuery(this.#handle, sql)
      : native.dbPoolQueryParams(this.#handle, sql, normalizeParams(params));
    return JSON.parse(json);
  }

  destroy(timeoutMs) {
    if (this.#closed) return true;
    if (timeoutMs !== undefined) {
      checkInt('timeoutMs', timeoutMs, 0);
      const ok = native.dbPoolDestroy(this.#handle, timeoutMs);
      if (ok) {
        this.#closed = true;
        this.#handle = undefined;
      }
      return ok;
    }
    this.#closed = true;
    native.dbPoolDestroy(this.#handle);
    this.#handle = undefined;
    return true;
  }
}

/** PostgreSQL client connection. */
class Postgres {
  #handle;
  #closed = false;

  constructor(conninfo) {
    nonEmpty('conninfo', conninfo);
    this.#handle = native.pgConnect(conninfo);
  }

  static connect(conninfo) {
    return new Postgres(conninfo);
  }

  get closed() {
    return this.#closed;
  }

  isConnected() {
    return !this.#closed && native.pgIsConnected(this.#handle);
  }

  ping() {
    if (this.#closed) return false;
    return native.pgPing(this.#handle);
  }

  lastError() {
    if (this.#closed) return '';
    return native.pgLastError(this.#handle);
  }

  setTimeout(timeoutMs) {
    if (this.#closed) throw new Error('the PostgreSQL connection is closed');
    checkInt('timeoutMs', timeoutMs, 0);
    native.pgSetTimeoutMs(this.#handle, timeoutMs);
  }

  exec(sql) {
    nonEmpty('sql', sql);
    if (this.#closed) throw new Error('the PostgreSQL connection is closed');
    native.pgExec(this.#handle, sql);
  }

  query(sql, params = []) {
    nonEmpty('sql', sql);
    if (this.#closed) throw new Error('the PostgreSQL connection is closed');
    const json = native.pgExecParams(this.#handle, sql, normalizeParams(params));
    return JSON.parse(json);
  }

  begin() {
    if (this.#closed) throw new Error('the PostgreSQL connection is closed');
    native.pgBegin(this.#handle);
  }

  commit() {
    if (this.#closed) throw new Error('the PostgreSQL connection is closed');
    native.pgCommit(this.#handle);
  }

  rollback() {
    if (this.#closed) throw new Error('the PostgreSQL connection is closed');
    native.pgRollback(this.#handle);
  }

  close() {
    if (this.#closed) return;
    this.#closed = true;
    native.pgDisconnect(this.#handle);
    this.#handle = undefined;
  }
}

/** MySQL / MariaDB client connection. */
class MySql {
  #handle;
  #closed = false;

  constructor(conninfo) {
    nonEmpty('conninfo', conninfo);
    this.#handle = native.mysqlConnect(conninfo);
  }

  static connect(conninfo) {
    return new MySql(conninfo);
  }

  get closed() {
    return this.#closed;
  }

  isConnected() {
    return !this.#closed && native.mysqlIsConnected(this.#handle);
  }

  ping() {
    if (this.#closed) return false;
    return native.mysqlPing(this.#handle);
  }

  lastError() {
    if (this.#closed) return '';
    return native.mysqlLastError(this.#handle);
  }

  exec(sql) {
    nonEmpty('sql', sql);
    if (this.#closed) throw new Error('the MySQL connection is closed');
    native.mysqlExec(this.#handle, sql);
  }

  query(sql, params = []) {
    nonEmpty('sql', sql);
    if (this.#closed) throw new Error('the MySQL connection is closed');
    const json = native.mysqlExecParams(this.#handle, sql, normalizeParams(params));
    return JSON.parse(json);
  }

  begin() {
    if (this.#closed) throw new Error('the MySQL connection is closed');
    native.mysqlBegin(this.#handle);
  }

  commit() {
    if (this.#closed) throw new Error('the MySQL connection is closed');
    native.mysqlCommit(this.#handle);
  }

  rollback() {
    if (this.#closed) throw new Error('the MySQL connection is closed');
    native.mysqlRollback(this.#handle);
  }

  close() {
    if (this.#closed) return;
    this.#closed = true;
    native.mysqlDisconnect(this.#handle);
    this.#handle = undefined;
  }
}

/** Schema migration helpers over a SQLite Db handle. */
const migrate = {
  up(db, migrations) {
    return native.migrateUp(requireDbHandle(db), normalizeMigrations(migrations));
  },
  down(db, migrations, steps = 0) {
    checkInt('steps', steps, 0);
    return native.migrateDown(requireDbHandle(db), normalizeMigrations(migrations), steps);
  },
  version(db) {
    return native.migrateVersion(requireDbHandle(db));
  },
};

/** NukeDB persistent in-memory SQLite mirror helpers. */
const nukeDb = {
  init(path, syncIntervalMs = 0) {
    nonEmpty('path', path);
    checkInt('syncIntervalMs', syncIntervalMs, 0);
    native.nukeInit(path, syncIntervalMs);
  },
  close() {
    native.nukeClose();
  },
  getDb() {
    const handle = native.nukeGetDb();
    return handle === null ? null : new Db(FROM_NATIVE, handle, false);
  },
  forceDiskMode() {
    native.nukeForceDiskMode();
  },
};

/** Encrypts a SQLite database image Buffer using a 32-byte KEK. */
function cryptSeal(key, data) {
  const keyBuf = toBuffer('key', key);
  if (keyBuf.length !== 32) throw new RangeError('key must be exactly 32 bytes');
  const dataBuf = toBuffer('data', data);
  return native.dbCryptSeal(keyBuf, dataBuf);
}

/** Decrypts a sealed v3 SQLite database image Buffer using a 32-byte KEK. */
function cryptOpen(key, blob) {
  const keyBuf = toBuffer('key', key);
  if (keyBuf.length !== 32) throw new RangeError('key must be exactly 32 bytes');
  const blobBuf = toBuffer('blob', blob);
  return native.dbCryptOpen(keyBuf, blobBuf);
}

module.exports = {
  Db, DbPool, Postgres, MySql, migrate, nukeDb, cryptOpen, cryptSeal,
};
