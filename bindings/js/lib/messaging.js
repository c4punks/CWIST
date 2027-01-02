'use strict';

const native = require('./native');

const HANDLE = Symbol('cwist.messaging.handle');
const JOB_HANDLE = Symbol('cwist.messaging.jobHandle');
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

function checkNonNegative(what, value) {
  if (typeof value !== 'number' || !Number.isFinite(value) || value < 0) {
    throw new RangeError(`${what} must be a non-negative finite number`);
  }
  return value;
}

function toPayload(what, value) {
  if (typeof value === 'string') return value;
  if (Buffer.isBuffer(value)) return value;
  if (value instanceof Uint8Array) {
    return Buffer.from(value.buffer, value.byteOffset, value.byteLength);
  }
  throw new TypeError(`${what} must be a string, Buffer, or Uint8Array`);
}

function normalizeArgv(args) {
  if (!Array.isArray(args) || args.length === 0) {
    throw new TypeError('args must be a non-empty array');
  }
  return args.map((item) => toPayload('argument', item));
}

function checkQueueOpts(opts) {
  if (!opts || typeof opts !== 'object' || Array.isArray(opts)) {
    throw new TypeError('options must be an object');
  }
  nonEmpty('options.name', opts.name);
  if (opts.consumer !== undefined && opts.consumer !== null && typeof opts.consumer !== 'string') {
    throw new TypeError('options.consumer must be a string');
  }
  if (opts.visibilityTimeoutMs !== undefined) {
    checkNonNegative('options.visibilityTimeoutMs', opts.visibilityTimeoutMs);
  }
  if (opts.maxRetries !== undefined) {
    checkInt('options.maxRetries', opts.maxRetries, 0);
  }
  if (opts.retryDelayMs !== undefined) {
    checkNonNegative('options.retryDelayMs', opts.retryDelayMs);
  }
  return opts;
}

/** Single RESP2 Redis connection. */
class Redis {
  #handle;
  #closed = false;

  constructor(host = '127.0.0.1', port = 6379) {
    nonEmpty('host', host);
    checkInt('port', port, 1, 65535);
    this.#handle = native.redisConnect(host, port);
  }

  static connect(host = '127.0.0.1', port = 6379) {
    return new Redis(host, port);
  }

  get [HANDLE]() {
    return this.#handle;
  }

  get closed() {
    return this.#closed;
  }

  auth(password, username = null) {
    if (this.#closed) throw new Error('the Redis connection is closed');
    nonEmpty('password', password);
    if (username !== null && typeof username !== 'string') {
      throw new TypeError('username must be a string or null');
    }
    native.redisAuth(this.#handle, username ?? '', password);
  }

  select(database) {
    if (this.#closed) throw new Error('the Redis connection is closed');
    checkInt('database', database, 0);
    native.redisSelect(this.#handle, database);
  }

  setTimeout(timeoutMs) {
    if (this.#closed) throw new Error('the Redis connection is closed');
    checkInt('timeoutMs', timeoutMs, 1);
    native.redisSetTimeout(this.#handle, timeoutMs);
  }

  ping() {
    if (this.#closed) throw new Error('the Redis connection is closed');
    return native.redisPing(this.#handle);
  }

  get(key) {
    if (this.#closed) throw new Error('the Redis connection is closed');
    nonEmpty('key', key);
    return native.redisGet(this.#handle, key);
  }

  set(key, value, ttlSeconds) {
    if (this.#closed) throw new Error('the Redis connection is closed');
    nonEmpty('key', key);
    if (typeof value !== 'string') throw new TypeError('value must be a string');
    const ttl = ttlSeconds === undefined ? 0 : checkInt('ttlSeconds', ttlSeconds, 1);
    native.redisSet(this.#handle, key, value, ttl);
  }

  del(key) {
    if (this.#closed) throw new Error('the Redis connection is closed');
    nonEmpty('key', key);
    native.redisDel(this.#handle, key);
  }

  command(cmd) {
    if (this.#closed) throw new Error('the Redis connection is closed');
    nonEmpty('cmd', cmd);
    return native.redisCommand(this.#handle, cmd);
  }

  commandArgv(args) {
    if (this.#closed) throw new Error('the Redis connection is closed');
    return native.redisCommandArgv(this.#handle, normalizeArgv(args));
  }

  commandArgvReply(args) {
    if (this.#closed) throw new Error('the Redis connection is closed');
    return native.redisCommandArgvReply(this.#handle, normalizeArgv(args));
  }

  close() {
    if (this.#closed) return;
    this.#closed = true;
    native.redisClose(this.#handle);
    this.#handle = undefined;
  }
}

/** Redis connection pool. */
class RedisPool {
  #handle;
  #closed = false;

  constructor(host = '127.0.0.1', port = 6379, maxConns = 4) {
    nonEmpty('host', host);
    checkInt('port', port, 1, 65535);
    checkInt('maxConns', maxConns, 1);
    this.#handle = native.redisPoolCreate(host, port, maxConns);
  }

  get closed() {
    return this.#closed;
  }

  setAuth(password) {
    if (this.#closed) throw new Error('the Redis pool is closed');
    if (password !== null && password !== undefined && typeof password !== 'string') {
      throw new TypeError('password must be a string or null');
    }
    native.redisPoolSetAuth(this.#handle, password ?? '');
  }

  setDb(dbIndex) {
    if (this.#closed) throw new Error('the Redis pool is closed');
    checkInt('dbIndex', dbIndex, 0);
    native.redisPoolSetDb(this.#handle, dbIndex);
  }

  get(key) {
    if (this.#closed) throw new Error('the Redis pool is closed');
    nonEmpty('key', key);
    return native.redisPoolGet(this.#handle, key);
  }

  set(key, value, ttlSeconds) {
    if (this.#closed) throw new Error('the Redis pool is closed');
    nonEmpty('key', key);
    if (typeof value !== 'string') throw new TypeError('value must be a string');
    const ttl = ttlSeconds === undefined ? 0 : checkInt('ttlSeconds', ttlSeconds, 1);
    native.redisPoolSet(this.#handle, key, value, ttl);
  }

  del(key) {
    if (this.#closed) throw new Error('the Redis pool is closed');
    nonEmpty('key', key);
    native.redisPoolDel(this.#handle, key);
  }

  command(args, timeoutMs) {
    if (this.#closed) throw new Error('the Redis pool is closed');
    const argv = normalizeArgv(args);
    if (timeoutMs === undefined) {
      return native.redisPoolCommandArgv(this.#handle, argv);
    }
    checkInt('timeoutMs', timeoutMs, 1);
    return native.redisPoolCommandArgvReplyTimeout(this.#handle, argv, timeoutMs);
  }

  destroy() {
    if (this.#closed) return;
    this.#closed = true;
    native.redisPoolDestroy(this.#handle);
    this.#handle = undefined;
  }
}

/** NATS client connection. */
class Nats {
  #handle;
  #closed = false;

  constructor(url = 'nats://127.0.0.1:4222') {
    nonEmpty('url', url);
    this.#handle = native.natsConnect(url);
  }

  static connect(url = 'nats://127.0.0.1:4222') {
    return new Nats(url);
  }

  get [HANDLE]() {
    return this.#handle;
  }

  get closed() {
    return this.#closed;
  }

  publish(subject, data) {
    if (this.#closed) throw new Error('the NATS connection is closed');
    nonEmpty('subject', subject);
    native.natsPublish(this.#handle, subject, toPayload('data', data));
  }

  flush(timeoutMs = 0) {
    if (this.#closed) throw new Error('the NATS connection is closed');
    checkInt('timeoutMs', timeoutMs, 0);
    native.natsFlush(this.#handle, timeoutMs);
  }

  close() {
    if (this.#closed) return;
    this.#closed = true;
    native.natsDestroy(this.#handle);
    this.#handle = undefined;
  }
}

/** A claimed durable job. */
class Job {
  #handle;
  #queue;
  #done = false;

  constructor(queue, handle, id, type, payload, attempts) {
    this.#queue = queue;
    this.#handle = handle;
    this.id = id;
    this.type = type;
    this.payload = payload;
    this.attempts = attempts;
  }

  get [JOB_HANDLE]() {
    return this.#handle;
  }

  get done() {
    return this.#done;
  }

  ack() {
    if (this.#done) return;
    this.#queue.ack(this);
    this.#done = true;
    this.#handle = undefined;
  }

  nack() {
    if (this.#done) return;
    this.#queue.nack(this);
    this.#done = true;
    this.#handle = undefined;
  }

  extendLease(extraMs) {
    if (this.#done) throw new Error('the job is already completed');
    this.#queue.extendLease(this, extraMs);
  }

  destroy() {
    if (this.#done) return;
    this.#done = true;
    native.jobDestroy(this.#handle);
    this.#handle = undefined;
  }
}

/** Durable job queue over Redis Streams or NATS JetStream. */
class JobQueue {
  #handle;
  #closed = false;

  constructor(handle) {
    this.#handle = handle;
  }

  static fromRedis(redis, opts) {
    if (!(redis instanceof Redis)) throw new TypeError('redis must be a Redis instance');
    if (redis.closed) throw new Error('the Redis connection is closed');
    return new JobQueue(native.jobQueueCreateRedis(redis[HANDLE], checkQueueOpts(opts)));
  }

  static fromNats(nats, opts) {
    if (!(nats instanceof Nats)) throw new TypeError('nats must be a Nats instance');
    if (nats.closed) throw new Error('the NATS connection is closed');
    return new JobQueue(native.jobQueueCreateNats(nats[HANDLE], checkQueueOpts(opts)));
  }

  get closed() {
    return this.#closed;
  }

  enqueue(payload, type = null) {
    if (this.#closed) throw new Error('the job queue is closed');
    if (type !== null && typeof type !== 'string') {
      throw new TypeError('type must be a string or null');
    }
    native.jobQueueEnqueue(this.#handle, toPayload('payload', payload), type);
  }

  enqueueDelayed(payload, delayMs, type = null) {
    if (this.#closed) throw new Error('the job queue is closed');
    checkNonNegative('delayMs', delayMs);
    if (type !== null && typeof type !== 'string') {
      throw new TypeError('type must be a string or null');
    }
    return native.jobQueueEnqueueDelayed(this.#handle, toPayload('payload', payload), type, delayMs);
  }

  claim(timeoutMs = 0) {
    if (this.#closed) throw new Error('the job queue is closed');
    checkNonNegative('timeoutMs', timeoutMs);
    const result = native.jobQueueClaim(this.#handle, timeoutMs);
    if (result === null) return null;
    const [handle, id, type, payload, attempts] = result;
    return new Job(this, handle, id, type, payload, attempts);
  }

  ack(job) {
    if (this.#closed) throw new Error('the job queue is closed');
    if (!(job instanceof Job)) throw new TypeError('job must be a Job instance');
    native.jobQueueAck(this.#handle, job[JOB_HANDLE]);
  }

  nack(job) {
    if (this.#closed) throw new Error('the job queue is closed');
    if (!(job instanceof Job)) throw new TypeError('job must be a Job instance');
    native.jobQueueNack(this.#handle, job[JOB_HANDLE]);
  }

  extendLease(job, extraMs) {
    if (this.#closed) throw new Error('the job queue is closed');
    if (!(job instanceof Job)) throw new TypeError('job must be a Job instance');
    checkNonNegative('extraMs', extraMs);
    native.jobQueueExtendLease(this.#handle, job[JOB_HANDLE], extraMs);
  }

  deadCount() {
    if (this.#closed) throw new Error('the job queue is closed');
    return native.jobQueueDeadCount(this.#handle);
  }

  replayDead(maxCount = 100) {
    if (this.#closed) throw new Error('the job queue is closed');
    checkInt('maxCount', maxCount, 1);
    return native.jobQueueReplayDead(this.#handle, maxCount);
  }

  destroy() {
    if (this.#closed) return;
    this.#closed = true;
    native.jobQueueDestroy(this.#handle);
    this.#handle = undefined;
  }
}

module.exports = { Redis, RedisPool, Nats, JobQueue };
