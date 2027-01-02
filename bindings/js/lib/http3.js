'use strict';

const native = require('./native');

const HANDLE = Symbol('cwist.http3.handle');
const FROM_NATIVE = Symbol('cwist.http3.fromNative');
const MAX_INT32 = 2 ** 31 - 1;
const MAX_DATAGRAM_READ = 16 * 1024 * 1024;
const FIELD_TYPES = {
  string: 0,
  int: 1,
  float: 2,
  bool: 3,
  object: 4,
  array: 5,
};

function nonEmpty(what, value) {
  if (typeof value !== 'string' || value === '') {
    throw new TypeError(`${what} must be a non-empty string`);
  }
  if (value.includes('\0')) {
    throw new TypeError(`${what} must not contain a NUL character`);
  }
  return value;
}

function checkText(what, value) {
  if (typeof value !== 'string') throw new TypeError(`${what} must be a string`);
  if (value.includes('\0')) throw new TypeError(`${what} must not contain a NUL character`);
  return value;
}

function checkInt(what, value, min, max = MAX_INT32) {
  if (!Number.isInteger(value) || value < min || value > max) {
    throw new RangeError(`${what} must be an integer between ${min} and ${max}`);
  }
  return value;
}

function checkPort(what, port, allowZero = false) {
  const min = allowZero ? 0 : 1;
  return checkInt(what, port, min, 65535);
}

function toBuffer(what, value) {
  if (Buffer.isBuffer(value)) return value;
  if (typeof value === 'string') return Buffer.from(value, 'utf8');
  if (value instanceof Uint8Array) {
    return Buffer.from(value.buffer, value.byteOffset, value.byteLength);
  }
  throw new TypeError(`${what} must be a string, Buffer, or Uint8Array`);
}

function toRawBuffer(what, value) {
  if (Buffer.isBuffer(value)) return value;
  if (value instanceof Uint8Array) {
    return Buffer.from(value.buffer, value.byteOffset, value.byteLength);
  }
  throw new TypeError(`${what} must be a Buffer or Uint8Array`);
}

function normalizeParams(params) {
  if (params === undefined) return [];
  if (!Array.isArray(params)) throw new TypeError('params must be an array');
  return params.map((value) => (value === null || value === undefined ? null : String(value)));
}

function normalizeStringArray(what, items) {
  if (!Array.isArray(items) || items.length === 0) {
    throw new TypeError(`${what} must be a non-empty array of strings`);
  }
  return items.map((s, i) => nonEmpty(`${what}[${i}]`, s));
}

function normalizeSchema(schema) {
  if (schema === undefined || schema === null) return null;
  if (!Array.isArray(schema)) throw new TypeError('schema must be an array of field descriptors');
  return schema.map((f, i) => {
    if (!f || typeof f !== 'object' || Array.isArray(f)) {
      throw new TypeError(`schema[${i}] must be an object`);
    }
    const typeId = typeof f.type === 'number' ? f.type : FIELD_TYPES[f.type];
    if (!Number.isInteger(typeId) || typeId < 0 || typeId > 5) {
      throw new TypeError(`schema[${i}].type is invalid`);
    }
    const name = nonEmpty(`schema[${i}].name`, f.name);
    const aliases = Array.isArray(f.aliases) ? f.aliases.map((a) => checkText('alias', a)) : [];
    if (aliases.length > 8) throw new RangeError(`schema[${i}].aliases cannot exceed 8 items`);
    return [typeId, Boolean(f.required), name, ...aliases];
  });
}

function flattenHeaders(headers) {
  if (!headers) return [];
  const pairs = [];
  if (Array.isArray(headers)) {
    for (const entry of headers) {
      if (!Array.isArray(entry) || entry.length !== 2) {
        throw new TypeError('header entries must be [name, value] pairs');
      }
      pairs.push(checkText('header name', String(entry[0])),
        checkText('header value', String(entry[1])));
    }
    return pairs;
  }
  if (typeof headers !== 'object') {
    throw new TypeError('headers must be an object or array of [name, value] pairs');
  }
  for (const [key, value] of Object.entries(headers)) {
    if (value === undefined || value === null) continue;
    pairs.push(checkText('header name', key), checkText('header value', String(value)));
  }
  return pairs;
}

function pairsToObject(pairs) {
  const out = Object.create(null);
  for (let i = 0; i < pairs.length; i += 2) {
    const key = pairs[i].toLowerCase();
    const val = pairs[i + 1];
    if (out[key] === undefined) {
      out[key] = val;
    } else if (Array.isArray(out[key])) {
      out[key].push(val);
    } else {
      out[key] = [out[key], val];
    }
  }
  return out;
}

/** Client-initiated WebTransport data stream. */
class WebTransportClientStream {
  #handle;
  #closed = false;

  constructor(token, handle) {
    if (token !== FROM_NATIVE) {
      throw new TypeError('WebTransportClientStream is created by WebTransportClientSession');
    }
    this.#handle = handle;
  }

  get closed() {
    return this.#closed;
  }

  read(maxBytes = 65536) {
    if (this.#closed) throw new Error('the WebTransport stream is closed');
    checkInt('maxBytes', maxBytes, 1, MAX_DATAGRAM_READ);
    return native.webTransportClientStreamRead(this.#handle, maxBytes);
  }

  write(data) {
    if (this.#closed) throw new Error('the WebTransport stream is closed');
    return native.webTransportClientStreamWrite(this.#handle, toBuffer('data', data));
  }

  flush() {
    if (this.#closed) throw new Error('the WebTransport stream is closed');
    return native.webTransportClientStreamFlush(this.#handle);
  }

  close() {
    if (this.#closed) return 0;
    this.#closed = true;
    const rc = native.webTransportClientStreamClose(this.#handle);
    this.#handle = undefined;
    return rc;
  }
}

/** Client-side WebTransport session owned by an Http3Client. */
class WebTransportClientSession {
  #handle;
  #closed = false;

  constructor(token, handle) {
    if (token !== FROM_NATIVE) {
      throw new TypeError('WebTransportClientSession is created by Http3Client.connectWebTransport');
    }
    this.#handle = handle;
  }

  get closed() {
    return this.#closed;
  }

  isOpen() {
    return !this.#closed && native.webTransportClientIsOpen(this.#handle);
  }

  openBidi() {
    if (this.#closed) throw new Error('the WebTransport session is closed');
    const st = native.webTransportClientOpenBidi(this.#handle);
    return st === null ? null : new WebTransportClientStream(FROM_NATIVE, st);
  }

  openUni() {
    if (this.#closed) throw new Error('the WebTransport session is closed');
    const st = native.webTransportClientOpenUni(this.#handle);
    return st === null ? null : new WebTransportClientStream(FROM_NATIVE, st);
  }

  sendDatagram(data) {
    if (this.#closed) throw new Error('the WebTransport session is closed');
    return native.webTransportClientSendDatagram(this.#handle, toBuffer('data', data));
  }

  close(code = 0, reason = '') {
    if (this.#closed) return 0;
    if (typeof code === 'bigint') {
      if (code < 0n || code > 0xffffffffffffffffn) {
        throw new RangeError('code must fit in uint64');
      }
    } else {
      checkInt('code', code, 0, Number.MAX_SAFE_INTEGER);
    }
    checkText('reason', reason);
    this.#closed = true;
    const rc = native.webTransportClientClose(this.#handle, code, reason);
    this.#handle = undefined;
    return rc;
  }
}

/** Synchronous HTTP/3 client backed by lsquic/BoringSSL. */
class Http3Client {
  #handle;
  #closed = false;

  constructor() {
    this.#handle = native.http3ClientCreate();
  }

  get closed() {
    return this.#closed;
  }

  #requireOpen() {
    if (this.#closed) throw new Error('the Http3Client is closed');
    return this.#handle;
  }

  setServer(host, port) {
    nonEmpty('host', host);
    checkPort('port', port, true);
    return native.http3ClientSetServer(this.#requireOpen(), host, port);
  }

  setCaBundle(caPath = null) {
    const path = caPath === null || caPath === undefined ? null : checkText('caPath', caPath);
    return native.http3ClientSetCaBundle(this.#requireOpen(), path);
  }

  setInsecure(enabled) {
    native.http3ClientSetInsecure(this.#requireOpen(), Boolean(enabled));
    return this;
  }

  setTimeout(timeoutMs) {
    checkInt('timeoutMs', timeoutMs, 0);
    native.http3ClientSetTimeoutMs(this.#requireOpen(), timeoutMs);
    return this;
  }

  setConnTimeout(timeoutMs) {
    checkInt('timeoutMs', timeoutMs, 0);
    native.http3ClientSetConnTimeoutMs(this.#requireOpen(), timeoutMs);
    return this;
  }

  enable0Rtt(enabled) {
    native.http3ClientEnable0Rtt(this.#requireOpen(), Boolean(enabled));
    return this;
  }

  enableDatagrams(enabled, checked = false) {
    const flag = Boolean(enabled);
    if (checked) {
      native.http3ClientEnableDatagramsChecked(this.#requireOpen(), flag);
    } else {
      native.http3ClientEnableDatagrams(this.#requireOpen(), flag);
    }
    return this;
  }

  enableDatagramChannel(enabled, checked = false) {
    const flag = Boolean(enabled);
    if (checked) {
      native.http3ClientEnableDatagramChannelChecked(this.#requireOpen(), flag);
      return 0;
    }
    return native.http3ClientEnableDatagramChannel(this.#requireOpen(), flag);
  }

  setMaxRetries(maxRetries) {
    checkInt('maxRetries', maxRetries, 0);
    native.http3ClientSetMaxRetries(this.#requireOpen(), maxRetries);
    return this;
  }

  setRetryDelay(delayMs) {
    checkInt('delayMs', delayMs, 0);
    native.http3ClientSetRetryDelayMs(this.#requireOpen(), delayMs);
    return this;
  }

  request(method, path, options = {}) {
    nonEmpty('path', path);
    const verb = nonEmpty('method', String(method).toUpperCase());
    const headerPairs = flattenHeaders(options.headers);
    const body = options.body === undefined || options.body === null
      ? null
      : toBuffer('body', options.body);
    const res = native.http3ClientRequest(this.#requireOpen(), path, verb, headerPairs, body);
    return {
      status: res.status,
      headers: pairsToObject(res.headers),
      rawHeaders: res.headers,
      body: res.body,
    };
  }

  get(path, options) {
    return this.request('GET', path, options);
  }

  post(path, body, options = {}) {
    return this.request('POST', path, { ...options, body });
  }

  sendDatagram(data) {
    return native.http3ClientSendDatagram(this.#requireOpen(), toBuffer('data', data));
  }

  recvDatagram(maxBytes = 65536) {
    checkInt('maxBytes', maxBytes, 1, MAX_DATAGRAM_READ);
    return native.http3ClientRecvDatagram(this.#requireOpen(), maxBytes);
  }

  getDatagramStats() {
    return native.http3ClientGetDatagramStats(this.#requireOpen());
  }

  poll(timeoutMs = 10) {
    checkInt('timeoutMs', timeoutMs, 0);
    return native.webTransportClientPoll(this.#requireOpen(), timeoutMs);
  }

  connectWebTransport(path, origin = null) {
    nonEmpty('path', path);
    const optOrigin = origin === null || origin === undefined ? null : checkText('origin', origin);
    const session = native.http3ClientWebTransportConnect(this.#requireOpen(), path, optOrigin);
    return new WebTransportClientSession(FROM_NATIVE, session);
  }

  close() {
    if (this.#closed) return;
    this.#closed = true;
    native.http3ClientDestroy(this.#handle);
    this.#handle = undefined;
  }
}

/** Leased connection from a PgPool. */
class PgPooledConn {
  #handle;
  #released = false;

  constructor(token, handle) {
    if (token !== FROM_NATIVE) throw new TypeError('PgPooledConn is created by PgPool.acquire');
    this.#handle = handle;
  }

  get released() {
    return this.#released;
  }

  exec(sql) {
    nonEmpty('sql', sql);
    if (this.#released) throw new Error('the pooled PostgreSQL connection is released');
    native.pgPoolConnExec(this.#handle, sql);
  }

  query(sql, params = []) {
    nonEmpty('sql', sql);
    if (this.#released) throw new Error('the pooled PostgreSQL connection is released');
    return JSON.parse(native.pgPoolConnExecParams(this.#handle, sql, normalizeParams(params)));
  }

  release() {
    if (this.#released) return;
    this.#released = true;
    native.pgPoolRelease(this.#handle);
    this.#handle = undefined;
  }
}

/** PostgreSQL connection pool. */
class PgPool {
  #handle;
  #closed = false;

  constructor(conninfo, size = 4) {
    nonEmpty('conninfo', conninfo);
    checkInt('size', size, 1);
    this.#handle = native.pgPoolCreate(conninfo, size);
  }

  get closed() {
    return this.#closed;
  }

  acquire() {
    if (this.#closed) throw new Error('the PostgreSQL pool is closed');
    const conn = native.pgPoolAcquire(this.#handle);
    return conn === null ? null : new PgPooledConn(FROM_NATIVE, conn);
  }

  release(conn) {
    if (!(conn instanceof PgPooledConn)) throw new TypeError('conn must be a PgPooledConn instance');
    conn.release();
  }

  exec(sql) {
    nonEmpty('sql', sql);
    if (this.#closed) throw new Error('the PostgreSQL pool is closed');
    native.pgPoolExec(this.#handle, sql);
  }

  query(sql, params = []) {
    nonEmpty('sql', sql);
    if (this.#closed) throw new Error('the PostgreSQL pool is closed');
    return JSON.parse(native.pgPoolExecParams(this.#handle, sql, normalizeParams(params)));
  }

  destroy() {
    if (this.#closed) return;
    this.#closed = true;
    native.pgPoolDestroy(this.#handle);
    this.#handle = undefined;
  }
}

/** Leased connection from a MySqlPool. */
class MySqlPooledConn {
  #handle;
  #released = false;

  constructor(token, handle) {
    if (token !== FROM_NATIVE) {
      throw new TypeError('MySqlPooledConn is created by MySqlPool.acquire');
    }
    this.#handle = handle;
  }

  get released() {
    return this.#released;
  }

  exec(sql) {
    nonEmpty('sql', sql);
    if (this.#released) throw new Error('the pooled MySQL connection is released');
    native.mysqlPoolConnExec(this.#handle, sql);
  }

  query(sql, params = []) {
    nonEmpty('sql', sql);
    if (this.#released) throw new Error('the pooled MySQL connection is released');
    return JSON.parse(native.mysqlPoolConnExecParams(this.#handle, sql, normalizeParams(params)));
  }

  release() {
    if (this.#released) return;
    this.#released = true;
    native.mysqlPoolRelease(this.#handle);
    this.#handle = undefined;
  }
}

/** MySQL / MariaDB connection pool. */
class MySqlPool {
  #handle;
  #closed = false;

  constructor(conninfo, size = 4) {
    nonEmpty('conninfo', conninfo);
    checkInt('size', size, 1);
    this.#handle = native.mysqlPoolCreate(conninfo, size);
  }

  get closed() {
    return this.#closed;
  }

  acquire() {
    if (this.#closed) throw new Error('the MySQL pool is closed');
    const conn = native.mysqlPoolAcquire(this.#handle);
    return conn === null ? null : new MySqlPooledConn(FROM_NATIVE, conn);
  }

  release(conn) {
    if (!(conn instanceof MySqlPooledConn)) {
      throw new TypeError('conn must be a MySqlPooledConn instance');
    }
    conn.release();
  }

  exec(sql) {
    nonEmpty('sql', sql);
    if (this.#closed) throw new Error('the MySQL pool is closed');
    native.mysqlPoolExec(this.#handle, sql);
  }

  query(sql, params = []) {
    nonEmpty('sql', sql);
    if (this.#closed) throw new Error('the MySQL pool is closed');
    return JSON.parse(native.mysqlPoolExecParams(this.#handle, sql, normalizeParams(params)));
  }

  destroy() {
    if (this.#closed) return;
    this.#closed = true;
    native.mysqlPoolDestroy(this.#handle);
    this.#handle = undefined;
  }
}

/** Standalone Redis client for expire() and publish(). */
class RedisPubClient {
  #handle;
  #closed = false;

  constructor(host, port = 6379) {
    nonEmpty('host', host);
    checkPort('port', port);
    this.#handle = native.redisClientOpen(host, port);
  }

  get closed() {
    return this.#closed;
  }

  expire(key, seconds) {
    nonEmpty('key', key);
    checkInt('seconds', seconds, 0);
    if (this.#closed) throw new Error('the RedisPubClient is closed');
    native.redisExpire(this.#handle, key, seconds);
  }

  publish(channel, message) {
    nonEmpty('channel', channel);
    checkText('message', message);
    if (this.#closed) throw new Error('the RedisPubClient is closed');
    native.redisPublish(this.#handle, channel, message);
  }

  close() {
    if (this.#closed) return;
    this.#closed = true;
    native.redisClientClose(this.#handle);
    this.#handle = undefined;
  }
}

/** Standalone Redis connection pool for publish(). */
class RedisPubPool {
  #handle;
  #closed = false;

  constructor(host, port = 6379, maxConns = 4) {
    nonEmpty('host', host);
    checkPort('port', port);
    checkInt('maxConns', maxConns, 1);
    this.#handle = native.redisPubPoolCreate(host, port, maxConns);
  }

  get closed() {
    return this.#closed;
  }

  publish(channel, message) {
    nonEmpty('channel', channel);
    checkText('message', message);
    if (this.#closed) throw new Error('the RedisPubPool is closed');
    native.redisPoolPublish(this.#handle, channel, message);
  }

  destroy() {
    if (this.#closed) return;
    this.#closed = true;
    native.redisPubPoolDestroy(this.#handle);
    this.#handle = undefined;
  }
}

/** Background-thread Redis SUBSCRIBE / PSUBSCRIBE handle. */
class RedisSubscriber {
  #handle;
  #closed = false;

  constructor(token, handle) {
    if (token !== FROM_NATIVE) {
      throw new TypeError('use RedisSubscriber.subscribe or RedisSubscriber.psubscribe');
    }
    this.#handle = handle;
  }

  static subscribe(host, port, channels, onMessage, onClose) {
    nonEmpty('host', host);
    checkPort('port', port);
    const list = normalizeStringArray('channels', channels);
    if (typeof onMessage !== 'function') throw new TypeError('onMessage must be a function');
    const handle = native.redisSubscribe(host, port, list, (kind, channel, value) => {
      if (kind === 'close') {
        if (typeof onClose === 'function') onClose(value);
      } else {
        onMessage(channel, value);
      }
    });
    return new RedisSubscriber(FROM_NATIVE, handle);
  }

  static psubscribe(host, port, patterns, onMessage, onClose) {
    nonEmpty('host', host);
    checkPort('port', port);
    const list = normalizeStringArray('patterns', patterns);
    if (typeof onMessage !== 'function') throw new TypeError('onMessage must be a function');
    const handle = native.redisPsubscribe(host, port, list, (kind, channel, value) => {
      if (kind === 'close') {
        if (typeof onClose === 'function') onClose(value);
      } else {
        onMessage(channel, value);
      }
    });
    return new RedisSubscriber(FROM_NATIVE, handle);
  }

  get closed() {
    return this.#closed;
  }

  stop() {
    if (this.#closed) return;
    this.#closed = true;
    native.redisSubStop(this.#handle);
    this.#handle = undefined;
  }
}

/** Standalone NATS client supporting subscribe, unsubscribe, publishString, and dispatch. */
class NatsSubClient {
  #handle;
  #closed = false;

  constructor(url) {
    nonEmpty('url', url);
    this.#handle = native.natsSubConnect(url);
  }

  get closed() {
    return this.#closed;
  }

  subscribe(subject, onMessage) {
    nonEmpty('subject', subject);
    if (typeof onMessage !== 'function') throw new TypeError('onMessage must be a function');
    if (this.#closed) throw new Error('the NatsSubClient is closed');
    native.natsSubSubscribe(this.#handle, subject, (kind, subj, payload) => {
      if (kind === 'message') onMessage(subj, payload);
    });
  }

  unsubscribe() {
    if (this.#closed) throw new Error('the NatsSubClient is closed');
    native.natsSubUnsubscribe(this.#handle);
  }

  publishString(subject, data) {
    nonEmpty('subject', subject);
    checkText('data', data);
    if (this.#closed) throw new Error('the NatsSubClient is closed');
    native.natsSubPublishString(this.#handle, subject, data);
  }

  dispatch() {
    if (this.#closed) throw new Error('the NatsSubClient is closed');
    native.natsSubDispatch(this.#handle);
  }

  close() {
    if (this.#closed) return;
    this.#closed = true;
    native.natsSubClose(this.#handle);
    this.#handle = undefined;
  }
}

/** Incremental streaming RFC 7578 multipart/form-data parser. */
class MultipartStream {
  #handle;
  #closed = false;

  constructor(contentType, callbacks = {}, options = {}) {
    nonEmpty('contentType', contentType);
    if (callbacks === null || typeof callbacks !== 'object') {
      throw new TypeError('callbacks must be an object');
    }
    const onBegin = callbacks.onPartBegin === undefined ? null : callbacks.onPartBegin;
    const onData = callbacks.onPartData === undefined ? null : callbacks.onPartData;
    const onEnd = callbacks.onPartEnd === undefined ? null : callbacks.onPartEnd;
    if (onBegin !== null && typeof onBegin !== 'function') {
      throw new TypeError('callbacks.onPartBegin must be a function');
    }
    if (onData !== null && typeof onData !== 'function') {
      throw new TypeError('callbacks.onPartData must be a function');
    }
    if (onEnd !== null && typeof onEnd !== 'function') {
      throw new TypeError('callbacks.onPartEnd must be a function');
    }
    const maxHeaderBytes = options.maxHeaderBytes === undefined ? 0 : options.maxHeaderBytes;
    const maxParts = options.maxParts === undefined ? 0 : options.maxParts;
    checkInt('maxHeaderBytes', maxHeaderBytes, 0);
    checkInt('maxParts', maxParts, 0);
    this.#handle = native.multipartStreamCreate(
      contentType,
      onBegin,
      onData,
      onEnd,
      maxHeaderBytes,
      maxParts,
    );
  }

  get closed() {
    return this.#closed;
  }

  feed(chunk) {
    if (this.#closed) throw new Error('the MultipartStream is closed');
    return native.multipartStreamFeed(this.#handle, toBuffer('chunk', chunk));
  }

  finish() {
    if (this.#closed) throw new Error('the MultipartStream is closed');
    return native.multipartStreamFinish(this.#handle);
  }

  destroy() {
    if (this.#closed) return;
    this.#closed = true;
    native.multipartStreamDestroy(this.#handle);
    this.#handle = undefined;
  }
}

/** In-memory SQLite database image handle for serialize, strict/healed ops, and db_sync. */
class MemoryDb {
  #handle;
  #closed = false;

  constructor(image, readonly = false) {
    const buf = toRawBuffer('image', image);
    if (buf.length === 0) throw new RangeError('image buffer must not be empty');
    this.#handle = native.dbOpenMemory(buf, Boolean(readonly));
  }

  get [HANDLE]() {
    return this.#handle;
  }

  get closed() {
    return this.#closed;
  }

  exec(sql) {
    nonEmpty('sql', sql);
    if (this.#closed) throw new Error('the MemoryDb handle is closed');
    native.dbMemExec(this.#handle, sql);
  }

  serialize() {
    if (this.#closed) throw new Error('the MemoryDb handle is closed');
    return native.dbSerialize(this.#handle);
  }

  insertHealed(table, jsonStr, schema = null, threshold = 0) {
    nonEmpty('table', table);
    checkText('jsonStr', jsonStr);
    if (typeof threshold !== 'number' || Number.isNaN(threshold) || threshold < 0 || threshold > 1) {
      throw new RangeError('threshold must be between 0 and 1');
    }
    if (this.#closed) throw new Error('the MemoryDb handle is closed');
    native.dbInsertHealed(this.#handle, table, jsonStr, normalizeSchema(schema), threshold);
  }

  queryStrict(sql, schema = null) {
    nonEmpty('sql', sql);
    if (this.#closed) throw new Error('the MemoryDb handle is closed');
    return JSON.parse(native.dbQueryStrict(this.#handle, sql, normalizeSchema(schema)));
  }

  close() {
    if (this.#closed) return;
    this.#closed = true;
    native.dbCloseMemory(this.#handle);
    this.#handle = undefined;
  }
}

/** Decrypts a legacy unauthenticated v1 db_crypt blob using a 32-byte KEK. */
function cryptOpenLegacy(key, blob) {
  const keyBuf = toRawBuffer('key', key);
  if (keyBuf.length !== 32) throw new RangeError('key must be exactly 32 bytes');
  return native.dbCryptOpenLegacy(keyBuf, toRawBuffer('blob', blob));
}

/** Opens a SQLite database behind an in-process AF_UNIX socket fd (caller must close fd). */
function transferSqliteToSocket(path = ':memory:') {
  nonEmpty('path', path);
  return native.dbTransferSqliteToSocket(path);
}

/** One-shot encrypted SQLite sync helpers over TCP (serve() blocks for one connection). */
const dbSync = {
  serve(memDb, key, port = 9877) {
    if (!(memDb instanceof MemoryDb)) throw new TypeError('memDb must be a MemoryDb instance');
    if (memDb.closed) throw new Error('the MemoryDb handle is closed');
    const keyBuf = toRawBuffer('key', key);
    if (keyBuf.length !== 32) throw new RangeError('key must be exactly 32 bytes');
    checkPort('port', port);
    return native.dbSyncServe(memDb[HANDLE], keyBuf, port);
  },
  pull(host, port, key) {
    nonEmpty('host', host);
    checkPort('port', port);
    const keyBuf = toRawBuffer('key', key);
    if (keyBuf.length !== 32) throw new RangeError('key must be exactly 32 bytes');
    return native.dbSyncPull(host, port, keyBuf);
  },
};

/** RDBMS provider detection helpers. */
const rdbms = {
  providerName(provider) {
    checkInt('provider', provider, 0);
    return native.rdbmsProviderName(provider);
  },
  probePort(port) {
    checkPort('port', port);
    return native.rdbmsProbePort(port);
  },
};

module.exports = {
  Http3Client,
  WebTransportClientSession,
  WebTransportClientStream,
  PgPool,
  PgPooledConn,
  MySqlPool,
  MySqlPooledConn,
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
};
