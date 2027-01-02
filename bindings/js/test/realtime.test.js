'use strict';

const assert = require('node:assert/strict');
const { test } = require('node:test');

let native = null;
let realtime = null;
try {
  native = require('../lib/native');
  realtime = require('../lib/realtime');
} catch {
  // Native addon may not be built yet.
}

const hasRealtimeNative = Boolean(native && typeof native.pbWriterCreate === 'function');

test('realtime module exports expected classes, functions, and enums',
  { skip: !realtime && 'addon not built' }, () => {
    for (const name of [
      'WS_OPCODE',
      'GRPC_STATUS',
      'GRPC_LB_POLICY',
      'GRPC_CHANNEL_STATE',
      'PB_WIRE_TYPE',
      'WEBRTC_DATA_TYPE',
      'LIVEMSG_TRANSPORT',
      'LIVEMSG_CODEC',
    ]) {
      assert.equal(typeof realtime[name], 'object', `missing enum ${name}`);
    }
    for (const name of [
      'websocketUpgradeResponse',
      'WebSocketConnection',
      'SseResponse',
      'GraphqlEventSource',
      'graphqlParseSubscription',
      'graphqlPublish',
      'graphqlServe',
      'graphqlWsUpgradeResponse',
      'graphqlWsUpgrade',
      'GraphqlWsEndpoint',
      'grpcEncodeMessage',
      'grpcDecodeMessage',
      'grpcDecodeNextMessage',
      'grpcParseTimeout',
      'grpcMetadataGet',
      'grpcMetadataGetBinary',
      'grpcBuildResponse',
      'grpcBuildError',
      'GrpcDecoder',
      'GrpcCall',
      'GrpcClient',
      'GrpcChannelCall',
      'GrpcChannel',
      'ProtoWriter',
      'ProtoReader',
      'WebRtcConnection',
      'WebRtcContext',
      'LiveMsg',
    ]) {
      assert.equal(typeof realtime[name], 'function', `missing export ${name}`);
    }
  });

test('realtime argument validation',
  { skip: !realtime && 'addon not built' }, () => {
    const {
      WebSocketConnection,
      GraphqlEventSource,
      graphqlParseSubscription,
      graphqlPublish,
      GrpcClient,
      GrpcChannel,
      WebRtcContext,
      LiveMsg,
    } = realtime;
    assert.throws(() => WebSocketConnection.upgrade('GET / HTTP/1.1\r\n\r\n', -1), RangeError);
    assert.throws(() => graphqlParseSubscription(''), /query/);
    assert.throws(() => graphqlPublish(''), /topic/);
    assert.throws(() => new GrpcClient('', 50051), /host/);
    assert.throws(() => new GrpcClient('127.0.0.1', 0), RangeError);
    assert.throws(() => new GrpcChannel(''), /target/);
    assert.throws(() => new WebRtcContext(70000), RangeError);
    assert.throws(() => new LiveMsg({ port: 70000 }), RangeError);
    const es = new GraphqlEventSource();
    assert.throws(() => es.addTopic(''), /topic/);
    es.destroy();
  });

test('realtime protobuf, sse, and grpc framing round-trips',
  { skip: !hasRealtimeNative && 'realtime native functions not built' }, () => {
    const w = new realtime.ProtoWriter();
    w.reserve(64);
    w.writeUint64(1, 42n);
    w.writeString(2, 'cwist');
    w.writeBool(3, true);
    w.writeFixed32(4, 0x12345678);
    w.writeDouble(5, 3.5);
    const buf = w.toBuffer();
    w.free();

    const r = new realtime.ProtoReader(buf);
    const f1 = r.readField();
    assert.equal(f1.number, 1);
    assert.equal(f1.varint, 42n);
    const f2 = r.readField();
    assert.equal(f2.number, 2);
    assert.equal(f2.bytes.toString('utf8'), 'cwist');
    const f3 = r.readField();
    assert.equal(f3.number, 3);
    assert.equal(f3.varint, 1n);
    assert.equal(r.skipField(f3), true);
    r.close();

    const sse = new realtime.SseResponse();
    sse.comment('keepalive').event('ping', 'hello', '1', 1000);
    const sseObj = sse.toObject();
    sse.destroy();
    assert.equal(sseObj.status, 200);
    assert.match(sseObj.body.toString('utf8'), /event: ping/);

    const frame = realtime.grpcEncodeMessage(Buffer.from('abc'), false);
    const decoded = realtime.grpcDecodeMessage(frame);
    assert.equal(decoded.compressed, false);
    assert.equal(decoded.data.toString('utf8'), 'abc');

    const dec = new realtime.GrpcDecoder(0);
    const msgs = dec.feed(frame);
    dec.destroy();
    assert.equal(msgs.length, 1);
    assert.equal(msgs[0].data.toString('utf8'), 'abc');

    assert.equal(realtime.grpcParseTimeout('2S'), 2000n);
  });

test('realtime native exports exist when built',
  { skip: !hasRealtimeNative && 'realtime native functions not built' }, () => {
    for (const fn of [
      'websocketUpgradeResponse',
      'websocketUpgrade',
      'websocketRequest',
      'websocketSend',
      'websocketSendFragments',
      'websocketSendSequenced',
      'websocketReceive',
      'websocketReceiveSequenced',
      'websocketClose',
      'websocketDestroy',
      'sseResponseCreate',
      'sseResponseEvent',
      'sseResponseComment',
      'sseResponseWrite',
      'sseResponseToObject',
      'sseResponseDestroy',
      'graphqlEventSourceCreate',
      'graphqlEventSourceAddTopic',
      'graphqlEventSourceDestroy',
      'graphqlParseSubscription',
      'graphqlPublish',
      'graphqlServe',
      'graphqlWsCreate',
      'graphqlWsDestroy',
      'graphqlWsSetMaxOperations',
      'graphqlWsAddSubscription',
      'graphqlWsUpgradeResponse',
      'graphqlWsUpgrade',
      'grpcEncodeMessage',
      'grpcDecodeMessage',
      'grpcDecodeNextMessage',
      'grpcDecoderCreate',
      'grpcDecoderFeed',
      'grpcDecoderDestroy',
      'grpcParseTimeout',
      'grpcMetadataGet',
      'grpcMetadataGetBinary',
      'grpcBuildResponse',
      'grpcBuildError',
      'grpcClientConnect',
      'grpcClientClose',
      'grpcClientDead',
      'grpcCallStart',
      'grpcCallAwaitHeaders',
      'grpcCallCommitted',
      'grpcCallRefused',
      'grpcCallRetryPushbackMs',
      'grpcCallStatus',
      'grpcCallRecv',
      'grpcCallFinish',
      'grpcCallCancel',
      'grpcCallDestroy',
      'grpcChannelConnect',
      'grpcChannelClose',
      'grpcChannelGetState',
      'grpcChannelApplyServiceConfigJson',
      'grpcChannelCallStart',
      'grpcChannelCallRecv',
      'grpcChannelCallFinish',
      'grpcChannelCallCancel',
      'grpcChannelCallAttempts',
      'grpcChannelCallDestroy',
      'grpcChannelUnary',
      'pbWriterCreate',
      'pbWriterFree',
      'pbWriterReserve',
      'pbWriterToBuffer',
      'pbWriteVarint',
      'pbWriteKey',
      'pbWriteRaw32',
      'pbWriteRaw64',
      'pbWriteUint64Field',
      'pbWriteInt64Field',
      'pbWriteBoolField',
      'pbWriteFixed32Field',
      'pbWriteFixed64Field',
      'pbWriteFloatField',
      'pbWriteDoubleField',
      'pbWriteBytesField',
      'pbWriteStringField',
      'pbReaderCreate',
      'pbReaderClose',
      'pbReaderReadVarint',
      'pbReaderReadField',
      'pbReaderSkipField',
      'webrtcCtxCreate',
      'webrtcCtxFree',
      'webrtcCtxPort',
      'webrtcCtxFingerprint',
      'webrtcCtxConnectionCount',
      'webrtcCtxSetMessageHandler',
      'webrtcCtxSetChannelHandler',
      'webrtcCtxSetCloseHandler',
      'webrtcHandleOffer',
      'webrtcConnSend',
      'webrtcConnBufferedAmount',
      'webrtcConnRetain',
      'webrtcConnRelease',
      'webrtcConnClose',
      'livemsgCreate',
      'livemsgWebrtcOffer',
      'livemsgDestroy',
    ]) {
      assert.equal(typeof native[fn], 'function', `missing native export ${fn}`);
    }
  });
