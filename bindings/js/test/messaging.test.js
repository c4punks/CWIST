'use strict';

const assert = require('node:assert/strict');
const { test } = require('node:test');

let native = null;
let messaging = null;
try {
  native = require('../lib/native');
  messaging = require('../lib/messaging');
} catch {
  // Native addon may not be built yet.
}

const hasMessagingNative = Boolean(native && typeof native.redisConnect === 'function');

test('messaging module exports expected classes',
  { skip: !messaging && 'addon not built' }, () => {
    const { Redis, RedisPool, Nats, JobQueue } = messaging;
    assert.equal(typeof Redis, 'function');
    assert.equal(typeof RedisPool, 'function');
    assert.equal(typeof Nats, 'function');
    assert.equal(typeof JobQueue, 'function');
  });

test('messaging argument validation',
  { skip: !messaging && 'addon not built' }, () => {
    const { Redis, RedisPool, Nats, JobQueue } = messaging;
    assert.throws(() => new Redis('', 6379), /host/);
    assert.throws(() => new Redis('127.0.0.1', 0), RangeError);
    assert.throws(() => new Redis('127.0.0.1', 70000), RangeError);
    assert.throws(() => new RedisPool('', 6379, 2), /host/);
    assert.throws(() => new RedisPool('127.0.0.1', 6379, 0), RangeError);
    assert.throws(() => new Nats(''), /url/);
    assert.throws(() => JobQueue.fromRedis({}, { name: 'q' }), TypeError);
    assert.throws(() => JobQueue.fromNats({}, { name: 'q' }), TypeError);
  });

test('messaging native exports exist when built',
  { skip: !hasMessagingNative && 'messaging native functions not built' }, () => {
    for (const fn of [
      'redisConnect',
      'redisClose',
      'redisSetTimeout',
      'redisAuth',
      'redisSelect',
      'redisPing',
      'redisGet',
      'redisSet',
      'redisDel',
      'redisCommand',
      'redisCommandArgv',
      'redisCommandArgvReply',
      'redisPoolCreate',
      'redisPoolDestroy',
      'redisPoolSetAuth',
      'redisPoolSetDb',
      'redisPoolGet',
      'redisPoolSet',
      'redisPoolDel',
      'redisPoolCommandArgv',
      'redisPoolCommandArgvReplyTimeout',
      'natsConnect',
      'natsPublish',
      'natsFlush',
      'natsDestroy',
      'jobQueueCreateRedis',
      'jobQueueCreateNats',
      'jobQueueDestroy',
      'jobQueueEnqueue',
      'jobQueueEnqueueDelayed',
      'jobQueueClaim',
      'jobQueueAck',
      'jobQueueNack',
      'jobQueueExtendLease',
      'jobDestroy',
      'jobQueueDeadCount',
      'jobQueueReplayDead',
    ]) {
      assert.equal(typeof native[fn], 'function', `missing native export ${fn}`);
    }
  });
