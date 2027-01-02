'use strict';

const native = require('./native');

const MAX_INT32 = 2 ** 31 - 1;

const WS_OPCODE = Object.freeze({
  CONTINUATION: 0x0,
  TEXT: 0x1,
  BINARY: 0x2,
  CLOSE: 0x8,
  PING: 0x9,
  PONG: 0xa,
});

const GRPC_STATUS = Object.freeze({
  OK: 0,
  CANCELLED: 1,
  UNKNOWN: 2,
  INVALID_ARGUMENT: 3,
  DEADLINE_EXCEEDED: 4,
  NOT_FOUND: 5,
  ALREADY_EXISTS: 6,
  PERMISSION_DENIED: 7,
  RESOURCE_EXHAUSTED: 8,
  FAILED_PRECONDITION: 9,
  ABORTED: 10,
  OUT_OF_RANGE: 11,
  UNIMPLEMENTED: 12,
  INTERNAL: 13,
  UNAVAILABLE: 14,
  DATA_LOSS: 15,
  UNAUTHENTICATED: 16,
});

const GRPC_LB_POLICY = Object.freeze({
  PICK_FIRST: 0,
  ROUND_ROBIN: 1,
});

const GRPC_CHANNEL_STATE = Object.freeze({
  IDLE: 0,
  CONNECTING: 1,
  READY: 2,
  TRANSIENT_FAILURE: 3,
  SHUTDOWN: 4,
});

const PB_WIRE_TYPE = Object.freeze({
  VARINT: 0,
  BIT64: 1,
  LEN: 2,
  BIT32: 5,
});

const WEBRTC_DATA_TYPE = Object.freeze({
  BINARY: 0,
  STRING: 1,
});

const LIVEMSG_TRANSPORT = Object.freeze({
  WS: 1 << 0,
  WEBRTC: 1 << 1,
});

const LIVEMSG_CODEC = Object.freeze({
  RAW: 0,
  JSON: 1,
});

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

function checkU64(what, value) {
  if (typeof value === 'bigint') {
    if (value < 0n || value > 0xffffffffffffffffn) {
      throw new RangeError(`${what} must fit in uint64`);
    }
    return value;
  }
  if (!Number.isSafeInteger(value) || value < 0) {
    throw new RangeError(`${what} must be a non-negative safe integer or BigInt`);
  }
  return value;
}

function checkI64(what, value) {
  if (typeof value === 'bigint') {
    if (value < -0x8000000000000000n || value > 0x7fffffffffffffffn) {
      throw new RangeError(`${what} must fit in int64`);
    }
    return value;
  }
  if (!Number.isInteger(value)) {
    throw new RangeError(`${what} must be an integer or BigInt`);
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

function normalizeOrigins(allowedOrigins) {
  if (allowedOrigins === undefined || allowedOrigins === null) return null;
  if (!Array.isArray(allowedOrigins)) {
    throw new TypeError('allowedOrigins must be an array of strings or null');
  }
  for (const origin of allowedOrigins) {
    if (typeof origin !== 'string') {
      throw new TypeError('allowedOrigins entries must be strings');
    }
  }
  return allowedOrigins;
}

/* --- WebSocket ------------------------------------------------------------ */

function websocketUpgradeResponse(rawRequest, allowedOrigins = null) {
  return native.websocketUpgradeResponse(
    toPayload('rawRequest', rawRequest),
    normalizeOrigins(allowedOrigins),
  );
}

class WebSocketConnection {
  #handle;
  #destroyed = false;

  constructor(handle) {
    this.#handle = handle;
  }

  static upgrade(rawRequest, clientFd, allowedOrigins = null) {
    checkInt('clientFd', clientFd, 0);
    return new WebSocketConnection(
      native.websocketUpgrade(
        toPayload('rawRequest', rawRequest),
        clientFd,
        normalizeOrigins(allowedOrigins),
      ),
    );
  }

  get destroyed() {
    return this.#destroyed;
  }

  request() {
    if (this.#destroyed) throw new Error('the WebSocket handle is destroyed');
    return native.websocketRequest(this.#handle);
  }

  send(opcode, data) {
    if (this.#destroyed) throw new Error('the WebSocket handle is destroyed');
    checkInt('opcode', opcode, 0, 0x0f);
    return native.websocketSend(this.#handle, opcode, toPayload('data', data));
  }

  sendFragments(opcode, fragments) {
    if (this.#destroyed) throw new Error('the WebSocket handle is destroyed');
    checkInt('opcode', opcode, 0, 0x0f);
    if (!Array.isArray(fragments)) {
      throw new TypeError('fragments must be an array');
    }
    return native.websocketSendFragments(
      this.#handle,
      opcode,
      fragments.map((f) => toPayload('fragment', f)),
    );
  }

  sendSequenced(data, chunkPayloadSize) {
    if (this.#destroyed) throw new Error('the WebSocket handle is destroyed');
    checkInt('chunkPayloadSize', chunkPayloadSize, 1, 65535);
    return native.websocketSendSequenced(
      this.#handle,
      toPayload('data', data),
      chunkPayloadSize,
    );
  }

  receive() {
    if (this.#destroyed) throw new Error('the WebSocket handle is destroyed');
    return native.websocketReceive(this.#handle);
  }

  receiveSequenced() {
    if (this.#destroyed) throw new Error('the WebSocket handle is destroyed');
    return native.websocketReceiveSequenced(this.#handle);
  }

  close() {
    if (this.#destroyed) throw new Error('the WebSocket handle is destroyed');
    native.websocketClose(this.#handle);
  }

  destroy() {
    if (this.#destroyed) return;
    this.#destroyed = true;
    native.websocketDestroy(this.#handle);
    this.#handle = undefined;
  }
}

/* --- SSE response builder ------------------------------------------------- */

class SseResponse {
  #handle;
  #destroyed = false;

  constructor() {
    this.#handle = native.sseResponseCreate();
  }

  get destroyed() {
    return this.#destroyed;
  }

  event(event, data, id = null, retryMs = -1) {
    if (this.#destroyed) throw new Error('the SSE response handle is destroyed');
    if (event !== null && typeof event !== 'string') {
      throw new TypeError('event must be a string or null');
    }
    if (id !== null && typeof id !== 'string') {
      throw new TypeError('id must be a string or null');
    }
    checkInt('retryMs', retryMs, -1);
    if (data !== null && typeof data !== 'string') {
      throw new TypeError('data must be a string or null');
    }
    native.sseResponseEvent(this.#handle, event, id, retryMs, data);
    return this;
  }

  comment(comment) {
    if (this.#destroyed) throw new Error('the SSE response handle is destroyed');
    if (typeof comment !== 'string') {
      throw new TypeError('comment must be a string');
    }
    native.sseResponseComment(this.#handle, comment);
    return this;
  }

  write(ev) {
    if (this.#destroyed) throw new Error('the SSE response handle is destroyed');
    if (!ev || typeof ev !== 'object' || Array.isArray(ev)) {
      throw new TypeError('event must be an object');
    }
    native.sseResponseWrite(this.#handle, ev);
    return this;
  }

  toObject() {
    if (this.#destroyed) throw new Error('the SSE response handle is destroyed');
    return native.sseResponseToObject(this.#handle);
  }

  destroy() {
    if (this.#destroyed) return;
    this.#destroyed = true;
    native.sseResponseDestroy(this.#handle);
    this.#handle = undefined;
  }
}

/* --- GraphQL subscriptions and HTTP adapter ------------------------------- */

class GraphqlEventSource {
  #handle;
  #destroyed = false;

  constructor() {
    this.#handle = native.graphqlEventSourceCreate();
  }

  get destroyed() {
    return this.#destroyed;
  }

  addTopic(topic) {
    if (this.#destroyed) throw new Error('the GraphQL event source is destroyed');
    nonEmpty('topic', topic);
    return native.graphqlEventSourceAddTopic(this.#handle, topic);
  }

  destroy() {
    if (this.#destroyed) return;
    this.#destroyed = true;
    native.graphqlEventSourceDestroy(this.#handle);
    this.#handle = undefined;
  }
}

function graphqlParseSubscription(query, variables = null) {
  nonEmpty('query', query);
  const varsJson = variables === null || variables === undefined
    ? null
    : (typeof variables === 'string' ? variables : JSON.stringify(variables));
  const parsed = native.graphqlParseSubscription(query, varsJson);
  if (parsed === null) return null;
  return {
    field: parsed.field,
    args: parsed.argsJson === null ? null : JSON.parse(parsed.argsJson),
  };
}

function graphqlPublish(topic, payload = null) {
  nonEmpty('topic', topic);
  const payloadJson = payload === null || payload === undefined
    ? null
    : (typeof payload === 'string' ? payload : JSON.stringify(payload));
  return native.graphqlPublish(topic, payloadJson);
}

function normalizeSchemaSpec(spec) {
  if (spec === null || spec === undefined) return null;
  if (typeof spec !== 'object' || Array.isArray(spec)) {
    throw new TypeError('spec must be an object or null');
  }
  const out = {};
  for (const kind of ['query', 'mutation']) {
    if (spec[kind] === undefined || spec[kind] === null) continue;
    if (typeof spec[kind] !== 'object' || Array.isArray(spec[kind])) {
      throw new TypeError(`spec.${kind} must be an object`);
    }
    const entries = {};
    for (const [k, v] of Object.entries(spec[kind])) {
      entries[k] = JSON.stringify(v);
    }
    out[kind] = entries;
  }
  return out;
}

function graphqlServe(rawRequest, spec = null) {
  return native.graphqlServe(toPayload('rawRequest', rawRequest), normalizeSchemaSpec(spec));
}

function graphqlWsUpgradeResponse(rawRequest, allowedOrigins = null) {
  return native.graphqlWsUpgradeResponse(
    toPayload('rawRequest', rawRequest),
    normalizeOrigins(allowedOrigins),
  );
}

function graphqlWsUpgrade(rawRequest, clientFd, allowedOrigins = null) {
  checkInt('clientFd', clientFd, 0);
  return native.graphqlWsUpgrade(
    toPayload('rawRequest', rawRequest),
    clientFd,
    normalizeOrigins(allowedOrigins),
  );
}

const GRAPHQL_WS_HANDLE = Symbol('cwist.realtime.graphqlWsHandle');

class GraphqlWsEndpoint {
  #handle;
  #destroyed = false;

  constructor(spec = null) {
    this.#handle = native.graphqlWsCreate(normalizeSchemaSpec(spec));
  }

  get [GRAPHQL_WS_HANDLE]() {
    if (this.#destroyed) throw new Error('the GraphQL WS endpoint is destroyed');
    return this.#handle;
  }

  get destroyed() {
    return this.#destroyed;
  }

  setMaxOperations(max) {
    if (this.#destroyed) throw new Error('the GraphQL WS endpoint is destroyed');
    checkInt('max', max, 0);
    native.graphqlWsSetMaxOperations(this.#handle, max);
  }

  addSubscription(field, topics) {
    if (this.#destroyed) throw new Error('the GraphQL WS endpoint is destroyed');
    nonEmpty('field', field);
    if (!Array.isArray(topics)) {
      throw new TypeError('topics must be an array of strings');
    }
    for (const topic of topics) nonEmpty('topic', topic);
    return native.graphqlWsAddSubscription(this.#handle, field, topics);
  }

  destroy() {
    if (this.#destroyed) return;
    this.#destroyed = true;
    native.graphqlWsDestroy(this.#handle);
    this.#handle = undefined;
  }
}

/* --- gRPC framing, decoder, metadata, responses --------------------------- */

function grpcEncodeMessage(payload, compressed = false) {
  return native.grpcEncodeMessage(toPayload('payload', payload), Boolean(compressed));
}

function grpcDecodeMessage(frame) {
  return native.grpcDecodeMessage(toPayload('frame', frame));
}

function grpcDecodeNextMessage(frames, offset = 0) {
  return native.grpcDecodeNextMessage(toPayload('frames', frames), checkU64('offset', offset));
}

function grpcParseTimeout(value) {
  if (typeof value !== 'string') throw new TypeError('value must be a string');
  return native.grpcParseTimeout(value);
}

function grpcMetadataGet(rawRequest, key) {
  nonEmpty('key', key);
  return native.grpcMetadataGet(toPayload('rawRequest', rawRequest), key);
}

function grpcMetadataGetBinary(rawRequest, key) {
  nonEmpty('key', key);
  return native.grpcMetadataGetBinary(toPayload('rawRequest', rawRequest), key);
}

function grpcBuildResponse(status, message, payload = Buffer.alloc(0)) {
  checkInt('status', status, 0, 16);
  if (message !== null && message !== undefined && typeof message !== 'string') {
    throw new TypeError('message must be a string or null');
  }
  return native.grpcBuildResponse(status, message ?? null, toPayload('payload', payload));
}

function grpcBuildError(status, message = null) {
  checkInt('status', status, 0, 16);
  if (message !== null && typeof message !== 'string') {
    throw new TypeError('message must be a string or null');
  }
  return native.grpcBuildError(status, message);
}

class GrpcDecoder {
  #handle;
  #destroyed = false;

  constructor(maxMessageSize = 0) {
    this.#handle = native.grpcDecoderCreate(checkU64('maxMessageSize', maxMessageSize));
  }

  get destroyed() {
    return this.#destroyed;
  }

  feed(chunk) {
    if (this.#destroyed) throw new Error('the gRPC decoder is destroyed');
    return native.grpcDecoderFeed(this.#handle, toPayload('chunk', chunk));
  }

  destroy() {
    if (this.#destroyed) return;
    this.#destroyed = true;
    native.grpcDecoderDestroy(this.#handle);
    this.#handle = undefined;
  }
}

/* --- gRPC client & call --------------------------------------------------- */

class GrpcCall {
  #handle;
  #destroyed = false;

  constructor(handle) {
    this.#handle = handle;
  }

  get destroyed() {
    return this.#destroyed;
  }

  awaitHeaders() {
    if (this.#destroyed) throw new Error('the gRPC call is destroyed');
    return native.grpcCallAwaitHeaders(this.#handle);
  }

  committed() {
    if (this.#destroyed) throw new Error('the gRPC call is destroyed');
    return native.grpcCallCommitted(this.#handle);
  }

  refused() {
    if (this.#destroyed) throw new Error('the gRPC call is destroyed');
    return native.grpcCallRefused(this.#handle);
  }

  retryPushbackMs() {
    if (this.#destroyed) throw new Error('the gRPC call is destroyed');
    return native.grpcCallRetryPushbackMs(this.#handle);
  }

  status() {
    if (this.#destroyed) throw new Error('the gRPC call is destroyed');
    return native.grpcCallStatus(this.#handle);
  }

  recv() {
    if (this.#destroyed) throw new Error('the gRPC call is destroyed');
    return native.grpcCallRecv(this.#handle);
  }

  finish() {
    if (this.#destroyed) throw new Error('the gRPC call is destroyed');
    return native.grpcCallFinish(this.#handle);
  }

  cancel() {
    if (this.#destroyed) throw new Error('the gRPC call is destroyed');
    native.grpcCallCancel(this.#handle);
  }

  destroy() {
    if (this.#destroyed) return;
    this.#destroyed = true;
    native.grpcCallDestroy(this.#handle);
    this.#handle = undefined;
  }
}

class GrpcClient {
  #handle;
  #closed = false;

  constructor(host, port, options = null) {
    nonEmpty('host', host);
    checkInt('port', port, 1, 65535);
    if (options !== null && (typeof options !== 'object' || Array.isArray(options))) {
      throw new TypeError('options must be an object or null');
    }
    this.#handle = native.grpcClientConnect(host, port, options);
  }

  static connect(host, port, options = null) {
    return new GrpcClient(host, port, options);
  }

  get closed() {
    return this.#closed;
  }

  dead() {
    if (this.#closed) throw new Error('the gRPC client is closed');
    return native.grpcClientDead(this.#handle);
  }

  startCall(method, request = Buffer.alloc(0), timeoutMs = 0, previousAttempts = 0) {
    if (this.#closed) throw new Error('the gRPC client is closed');
    nonEmpty('method', method);
    checkU64('timeoutMs', timeoutMs);
    checkInt('previousAttempts', previousAttempts, 0);
    return new GrpcCall(
      native.grpcCallStart(
        this.#handle,
        method,
        toPayload('request', request),
        timeoutMs,
        previousAttempts,
      ),
    );
  }

  close() {
    if (this.#closed) return;
    this.#closed = true;
    native.grpcClientClose(this.#handle);
    this.#handle = undefined;
  }
}

/* --- gRPC channel & channel call ------------------------------------------ */

class GrpcChannelCall {
  #handle;
  #destroyed = false;

  constructor(handle) {
    this.#handle = handle;
  }

  get destroyed() {
    return this.#destroyed;
  }

  recv() {
    if (this.#destroyed) throw new Error('the gRPC channel call is destroyed');
    return native.grpcChannelCallRecv(this.#handle);
  }

  finish() {
    if (this.#destroyed) throw new Error('the gRPC channel call is destroyed');
    return native.grpcChannelCallFinish(this.#handle);
  }

  cancel() {
    if (this.#destroyed) throw new Error('the gRPC channel call is destroyed');
    native.grpcChannelCallCancel(this.#handle);
  }

  attempts() {
    if (this.#destroyed) throw new Error('the gRPC channel call is destroyed');
    return native.grpcChannelCallAttempts(this.#handle);
  }

  destroy() {
    if (this.#destroyed) return;
    this.#destroyed = true;
    native.grpcChannelCallDestroy(this.#handle);
    this.#handle = undefined;
  }
}

class GrpcChannel {
  #handle;
  #closed = false;

  constructor(target, options = null) {
    nonEmpty('target', target);
    if (options !== null && (typeof options !== 'object' || Array.isArray(options))) {
      throw new TypeError('options must be an object or null');
    }
    this.#handle = native.grpcChannelConnect(target, options);
  }

  static connect(target, options = null) {
    return new GrpcChannel(target, options);
  }

  get closed() {
    return this.#closed;
  }

  getState() {
    if (this.#closed) throw new Error('the gRPC channel is closed');
    return native.grpcChannelGetState(this.#handle);
  }

  applyServiceConfig(configOrJson) {
    if (this.#closed) throw new Error('the gRPC channel is closed');
    const json = typeof configOrJson === 'string' ? configOrJson : JSON.stringify(configOrJson);
    native.grpcChannelApplyServiceConfigJson(this.#handle, json);
  }

  startCall(method, request = Buffer.alloc(0), timeoutMs = 0) {
    if (this.#closed) throw new Error('the gRPC channel is closed');
    nonEmpty('method', method);
    checkU64('timeoutMs', timeoutMs);
    return new GrpcChannelCall(
      native.grpcChannelCallStart(this.#handle, method, toPayload('request', request), timeoutMs),
    );
  }

  unary(method, request = Buffer.alloc(0), timeoutMs = 0) {
    if (this.#closed) throw new Error('the gRPC channel is closed');
    nonEmpty('method', method);
    checkU64('timeoutMs', timeoutMs);
    return native.grpcChannelUnary(this.#handle, method, toPayload('request', request), timeoutMs);
  }

  close() {
    if (this.#closed) return;
    this.#closed = true;
    native.grpcChannelClose(this.#handle);
    this.#handle = undefined;
  }
}

/* --- Protobuf wire writer & reader ---------------------------------------- */

class ProtoWriter {
  #handle;
  #freed = false;

  constructor() {
    this.#handle = native.pbWriterCreate();
  }

  get freed() {
    return this.#freed;
  }

  reserve(extra) {
    if (this.#freed) throw new Error('the protobuf writer is freed');
    native.pbWriterReserve(this.#handle, checkU64('extra', extra));
    return this;
  }

  writeVarint(value) {
    if (this.#freed) throw new Error('the protobuf writer is freed');
    native.pbWriteVarint(this.#handle, checkU64('value', value));
    return this;
  }

  writeKey(fieldNumber, wireType) {
    if (this.#freed) throw new Error('the protobuf writer is freed');
    checkInt('fieldNumber', fieldNumber, 1, 536870911);
    checkInt('wireType', wireType, 0, 7);
    native.pbWriteKey(this.#handle, fieldNumber, wireType);
    return this;
  }

  writeRaw32(value) {
    if (this.#freed) throw new Error('the protobuf writer is freed');
    checkInt('value', value, 0, 0xffffffff);
    native.pbWriteRaw32(this.#handle, value);
    return this;
  }

  writeRaw64(value) {
    if (this.#freed) throw new Error('the protobuf writer is freed');
    native.pbWriteRaw64(this.#handle, checkU64('value', value));
    return this;
  }

  writeUint64(fieldNumber, value) {
    if (this.#freed) throw new Error('the protobuf writer is freed');
    checkInt('fieldNumber', fieldNumber, 1, 536870911);
    native.pbWriteUint64Field(this.#handle, fieldNumber, checkU64('value', value));
    return this;
  }

  writeInt64(fieldNumber, value) {
    if (this.#freed) throw new Error('the protobuf writer is freed');
    checkInt('fieldNumber', fieldNumber, 1, 536870911);
    native.pbWriteInt64Field(this.#handle, fieldNumber, checkI64('value', value));
    return this;
  }

  writeBool(fieldNumber, value) {
    if (this.#freed) throw new Error('the protobuf writer is freed');
    checkInt('fieldNumber', fieldNumber, 1, 536870911);
    native.pbWriteBoolField(this.#handle, fieldNumber, Boolean(value));
    return this;
  }

  writeFixed32(fieldNumber, value) {
    if (this.#freed) throw new Error('the protobuf writer is freed');
    checkInt('fieldNumber', fieldNumber, 1, 536870911);
    checkInt('value', value, 0, 0xffffffff);
    native.pbWriteFixed32Field(this.#handle, fieldNumber, value);
    return this;
  }

  writeFixed64(fieldNumber, value) {
    if (this.#freed) throw new Error('the protobuf writer is freed');
    checkInt('fieldNumber', fieldNumber, 1, 536870911);
    native.pbWriteFixed64Field(this.#handle, fieldNumber, checkU64('value', value));
    return this;
  }

  writeFloat(fieldNumber, value) {
    if (this.#freed) throw new Error('the protobuf writer is freed');
    checkInt('fieldNumber', fieldNumber, 1, 536870911);
    if (typeof value !== 'number') throw new TypeError('value must be a number');
    native.pbWriteFloatField(this.#handle, fieldNumber, value);
    return this;
  }

  writeDouble(fieldNumber, value) {
    if (this.#freed) throw new Error('the protobuf writer is freed');
    checkInt('fieldNumber', fieldNumber, 1, 536870911);
    if (typeof value !== 'number') throw new TypeError('value must be a number');
    native.pbWriteDoubleField(this.#handle, fieldNumber, value);
    return this;
  }

  writeBytes(fieldNumber, data) {
    if (this.#freed) throw new Error('the protobuf writer is freed');
    checkInt('fieldNumber', fieldNumber, 1, 536870911);
    native.pbWriteBytesField(this.#handle, fieldNumber, toPayload('data', data));
    return this;
  }

  writeString(fieldNumber, value) {
    if (this.#freed) throw new Error('the protobuf writer is freed');
    checkInt('fieldNumber', fieldNumber, 1, 536870911);
    if (typeof value !== 'string') throw new TypeError('value must be a string');
    native.pbWriteStringField(this.#handle, fieldNumber, value);
    return this;
  }

  toBuffer() {
    if (this.#freed) throw new Error('the protobuf writer is freed');
    return native.pbWriterToBuffer(this.#handle);
  }

  free() {
    if (this.#freed) return;
    this.#freed = true;
    native.pbWriterFree(this.#handle);
    this.#handle = undefined;
  }
}

class ProtoReader {
  #handle;
  #closed = false;

  constructor(data) {
    this.#handle = native.pbReaderCreate(toPayload('data', data));
  }

  get closed() {
    return this.#closed;
  }

  readVarint() {
    if (this.#closed) throw new Error('the protobuf reader is closed');
    return native.pbReaderReadVarint(this.#handle);
  }

  readField() {
    if (this.#closed) throw new Error('the protobuf reader is closed');
    return native.pbReaderReadField(this.#handle);
  }

  skipField(field) {
    if (this.#closed) throw new Error('the protobuf reader is closed');
    if (!field || typeof field !== 'object') {
      throw new TypeError('field must be an object');
    }
    return native.pbReaderSkipField(this.#handle, field);
  }

  close() {
    if (this.#closed) return;
    this.#closed = true;
    native.pbReaderClose(this.#handle);
    this.#handle = undefined;
  }
}

/* --- WebRTC DataChannel --------------------------------------------------- */

class WebRtcConnection {
  #handle;

  constructor(handle) {
    this.#handle = handle;
  }

  send(channelId, data, type = WEBRTC_DATA_TYPE.BINARY) {
    checkInt('channelId', channelId, 0, 65535);
    checkInt('type', type, 0, 1);
    return native.webrtcConnSend(this.#handle, channelId, toPayload('data', data), type);
  }

  bufferedAmount() {
    return native.webrtcConnBufferedAmount(this.#handle);
  }

  retain() {
    native.webrtcConnRetain(this.#handle);
  }

  release() {
    native.webrtcConnRelease(this.#handle);
  }

  close() {
    native.webrtcConnClose(this.#handle);
  }
}

class WebRtcContext {
  #handle;
  #freed = false;

  constructor(port = 0) {
    checkInt('port', port, 0, 65535);
    this.#handle = native.webrtcCtxCreate(port);
  }

  get freed() {
    return this.#freed;
  }

  port() {
    if (this.#freed) throw new Error('the WebRTC context is freed');
    return native.webrtcCtxPort(this.#handle);
  }

  fingerprint() {
    if (this.#freed) throw new Error('the WebRTC context is freed');
    return native.webrtcCtxFingerprint(this.#handle);
  }

  connectionCount() {
    if (this.#freed) throw new Error('the WebRTC context is freed');
    return native.webrtcCtxConnectionCount(this.#handle);
  }

  setMessageHandler(handler) {
    if (this.#freed) throw new Error('the WebRTC context is freed');
    if (handler === null || handler === undefined) {
      native.webrtcCtxSetMessageHandler(this.#handle, null);
      return;
    }
    if (typeof handler !== 'function') throw new TypeError('handler must be a function or null');
    native.webrtcCtxSetMessageHandler(this.#handle, (connHandle, channelId, data, type) => {
      handler(new WebRtcConnection(connHandle), channelId, data, type);
    });
  }

  setChannelHandler(handler) {
    if (this.#freed) throw new Error('the WebRTC context is freed');
    if (handler === null || handler === undefined) {
      native.webrtcCtxSetChannelHandler(this.#handle, null);
      return;
    }
    if (typeof handler !== 'function') throw new TypeError('handler must be a function or null');
    native.webrtcCtxSetChannelHandler(this.#handle, (connHandle, channelId, label) => {
      handler(new WebRtcConnection(connHandle), channelId, label);
    });
  }

  setCloseHandler(handler) {
    if (this.#freed) throw new Error('the WebRTC context is freed');
    if (handler === null || handler === undefined) {
      native.webrtcCtxSetCloseHandler(this.#handle, null);
      return;
    }
    if (typeof handler !== 'function') throw new TypeError('handler must be a function or null');
    native.webrtcCtxSetCloseHandler(this.#handle, (connHandle) => {
      handler(new WebRtcConnection(connHandle));
    });
  }

  handleOffer(sdpOffer) {
    if (this.#freed) throw new Error('the WebRTC context is freed');
    nonEmpty('sdpOffer', sdpOffer);
    return native.webrtcHandleOffer(this.#handle, sdpOffer);
  }

  free() {
    if (this.#freed) return;
    this.#freed = true;
    native.webrtcCtxFree(this.#handle);
    this.#handle = undefined;
  }
}

/* --- livemsg runtime ------------------------------------------------------ */

class LiveMsg {
  #handle;
  #destroyed = false;

  constructor(options = {}) {
    if (!options || typeof options !== 'object' || Array.isArray(options)) {
      throw new TypeError('options must be an object');
    }
    const opts = {
      transport: options.transport ?? LIVEMSG_TRANSPORT.WEBRTC,
      codec: options.codec ?? LIVEMSG_CODEC.RAW,
      port: options.port ?? 0,
      udpPort: options.udpPort ?? 0,
      wsPath: options.wsPath ?? null,
      signalingPath: options.signalingPath ?? null,
    };
    checkInt('options.transport', opts.transport, 1, 3);
    checkInt('options.codec', opts.codec, 0, 1);
    checkInt('options.port', opts.port, 0, 65535);
    checkInt('options.udpPort', opts.udpPort, 0, 65535);
    this.#handle = native.livemsgCreate(opts);
  }

  get destroyed() {
    return this.#destroyed;
  }

  webrtcOffer(offerSdp) {
    if (this.#destroyed) throw new Error('the livemsg runtime is destroyed');
    nonEmpty('offerSdp', offerSdp);
    return native.livemsgWebrtcOffer(this.#handle, offerSdp);
  }

  destroy() {
    if (this.#destroyed) return;
    this.#destroyed = true;
    native.livemsgDestroy(this.#handle);
    this.#handle = undefined;
  }
}

module.exports = {
  WS_OPCODE,
  GRPC_STATUS,
  GRPC_LB_POLICY,
  GRPC_CHANNEL_STATE,
  PB_WIRE_TYPE,
  WEBRTC_DATA_TYPE,
  LIVEMSG_TRANSPORT,
  LIVEMSG_CODEC,
  websocketUpgradeResponse,
  WebSocketConnection,
  SseResponse,
  GraphqlEventSource,
  graphqlParseSubscription,
  graphqlPublish,
  graphqlServe,
  graphqlWsUpgradeResponse,
  graphqlWsUpgrade,
  GraphqlWsEndpoint,
  grpcEncodeMessage,
  grpcDecodeMessage,
  grpcDecodeNextMessage,
  grpcParseTimeout,
  grpcMetadataGet,
  grpcMetadataGetBinary,
  grpcBuildResponse,
  grpcBuildError,
  GrpcDecoder,
  GrpcCall,
  GrpcClient,
  GrpcChannelCall,
  GrpcChannel,
  ProtoWriter,
  ProtoReader,
  WebRtcConnection,
  WebRtcContext,
  LiveMsg,
};

Object.defineProperty(module.exports, 'unwrapGraphqlWsHandle', {
  value(endpoint) {
    if (endpoint instanceof GraphqlWsEndpoint) return endpoint[GRAPHQL_WS_HANDLE];
    return endpoint;
  },
  enumerable: false,
});
