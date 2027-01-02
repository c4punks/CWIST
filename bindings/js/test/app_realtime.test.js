'use strict';

const assert = require('node:assert/strict');
const { test } = require('node:test');

let native = null;
let appRealtime = null;
let realtime = null;
try {
  native = require('../lib/native');
  appRealtime = require('../lib/app_realtime');
  realtime = require('../lib/realtime');
} catch {
  // Native addon may not be built yet.
}

const hasAppRealtimeNative = Boolean(native && typeof native.appWsAsync === 'function');

test('app_realtime module exports expected classes, functions, and enums',
  { skip: !appRealtime && 'addon not built' }, () => {
    for (const name of ['RDBMS_PROVIDER', 'ENDPOINT_OPTS', 'WS_OPCODE', 'GRPC_STATUS']) {
      assert.equal(typeof appRealtime[name], 'object', `missing enum ${name}`);
    }
    for (const name of [
      'SyncWebSocketConnection',
      'AsyncWebSocketConnection',
      'SseStream',
      'GrpcServerStream',
      'WebTransportSession',
      'WebTransportStream',
      'RealtimeApp',
      'rdbmsMountRuntime',
      'dispatchMemory',
      'setErrorHandler',
      'mountGraphqlWs',
      'addWsRoute',
      'addWsAsyncRoute',
      'addSseRoute',
      'addGrpcUnary',
      'addGrpcStream',
      'cloneGrpcRoutes',
      'destroyGrpcRoutes',
      'useWebTransport',
      'setWebTransportNewStreamHandler',
    ]) {
      assert.equal(typeof appRealtime[name], 'function', `missing export ${name}`);
    }
  });

test('app_realtime argument validation',
  { skip: !appRealtime && 'addon not built' }, () => {
    const app = appRealtime.RealtimeApp ? {} : null;
    assert.throws(() => appRealtime.rdbmsMountRuntime(app, 99, 5432), RangeError);
    assert.throws(() => appRealtime.rdbmsMountRuntime(app, 1, 0), RangeError);
    assert.throws(() => appRealtime.addWsRoute(app, '', () => {}), TypeError);
    assert.throws(() => appRealtime.addWsRoute(app, '/ws', null), TypeError);
    assert.throws(() => appRealtime.addWsAsyncRoute(app, '/ws', {}), TypeError);
    assert.throws(() => appRealtime.addSseRoute(app, '', () => {}), TypeError);
    assert.throws(() => appRealtime.addGrpcUnary(app, '', 'M', () => {}), TypeError);
    assert.throws(() => appRealtime.addGrpcStream(app, 'S', '', () => {}), TypeError);
    assert.throws(() => appRealtime.mountGraphqlWs(app, '', {}), TypeError);
    assert.throws(() => appRealtime.setErrorHandler(app, 'nope'), TypeError);
    assert.throws(() => appRealtime.useWebTransport(app, 'nope'), TypeError);
  });

test('app_realtime native exports exist when built',
  { skip: !hasAppRealtimeNative && 'app_realtime native functions not built' }, () => {
    for (const fn of [
      'httpClientSetClientCert',
      'appRdbmsMountRuntime',
      'appDispatchMemory',
      'appSetErrorHandler',
      'errReplyFinish',
      'appGrpcRoutesClone',
      'appGrpcRoutesDestroy',
      'appGraphqlWs',
      'appWs',
      'wsSyncSend',
      'wsSyncReceive',
      'wsSyncClose',
      'wsSyncRequest',
      'wsSyncDone',
      'appWsAsync',
      'wsAsyncSend',
      'wsAsyncClose',
      'wsAsyncRequest',
      'appSseRoute',
      'sseStreamSend',
      'sseStreamComment',
      'sseStreamWrite',
      'sseStreamClose',
      'appGrpcUnary',
      'grpcUnaryReply',
      'appGrpcStream',
      'grpcStreamRecv',
      'grpcStreamSend',
      'grpcStreamClose',
      'grpcStreamCancelled',
      'grpcStreamDeadlineRemainingMs',
      'grpcStreamSetRetryPushback',
      'appUseWebTransport',
      'appWebTransportSetNewStreamHandler',
      'wtSessionReply',
      'wtOpenBidiStream',
      'wtOpenUniStream',
      'wtSendDatagram',
      'wtMaxDatagramSize',
      'wtCloseSession',
      'wtStreamRead',
      'wtStreamWrite',
      'wtStreamFlush',
      'wtStreamClose',
    ]) {
      assert.equal(typeof native[fn], 'function', `missing native export ${fn}`);
    }
  });

test('app_realtime in-memory dispatch, route registration, and private-struct fixes',
  { skip: !hasAppRealtimeNative && 'app_realtime native functions not built' }, () => {
    const app = new appRealtime.RealtimeApp();
    app.ws('/ws-sync', (conn) => conn.done());
    app.wsAsync('/ws-async', {
      onOpen() {},
      onMessage(conn, frame) {
        conn.send(frame.opcode, frame.payload);
      },
      onClose() {},
    });
    app.sse('/events', (_req, stream) => stream.close());
    assert.equal(app.grpcUnary('pkg.Echo', 'Say', (_req, msg, reply) => reply(msg.data)), true);
    assert.equal(app.grpcStream('pkg.Echo', 'Chat', (_req, stream) => stream.close()), true);

    const cloned = new appRealtime.RealtimeApp();
    assert.equal(cloned.cloneGrpcRoutesFrom(app), true);
    cloned.destroyGrpcRoutes();

    const gws = new realtime.GraphqlWsEndpoint(null);
    app.mountGraphqlWs('/graphql', gws);
    gws.destroy();

    const raw = app.dispatchMemory('GET /missing HTTP/1.1\r\nHost: localhost\r\n\r\n');
    assert.ok(Buffer.isBuffer(raw));
    assert.match(raw.toString('utf8'), /404/);

    const client = native.httpClientCreate();
    assert.equal(native.httpClientSetClientCert(client, null, null), true);
    assert.equal(native.httpClientSetClientCert(client, null, '/tmp/key.pem'), false);
    native.httpClientDestroy(client);

    const pool = native.dbPoolCreate(':memory:', 1);
    const conn = native.dbPoolAcquire(pool, 100);
    assert.ok(conn);
    assert.equal(native.dbPoolDestroy(pool, 0), false);
    native.dbPoolRelease(conn);
    assert.equal(native.dbPoolDestroy(pool, 0), true);
  });
