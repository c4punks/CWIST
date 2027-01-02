'use strict';

const native = require('./native');
const { unwrapGraphqlWsHandle } = require('./realtime');

const HANDLE = Symbol('cwist.appRealtime.handle');
const MAX_INT32 = 2 ** 31 - 1;

const RDBMS_PROVIDER = Object.freeze({
  NONE: 0,
  POSTGRES: 1,
  MYSQL: 2,
  MARIADB: 3,
  ORACLE: 4,
  MSSQL: 5,
});

const ENDPOINT_OPTS = Object.freeze({
  DYNAMIC: 1 << 0,
  FIXED: 1 << 1,
  FILE: 1 << 2,
  PUBLIC_FIXED: 1 << 3,
  DEFAULT: 1 << 0,
});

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
  if (typeof value !== 'string') {
    throw new TypeError(`${what} must be a string`);
  }
  if (value.includes('\0')) {
    throw new TypeError(`${what} must not contain a NUL character`);
  }
  return value;
}

function checkOptionalText(what, value) {
  if (value === null || value === undefined) return null;
  return checkText(what, value);
}

function checkInt(what, value, min, max = MAX_INT32) {
  if (!Number.isInteger(value) || value < min || value > max) {
    throw new RangeError(`${what} must be an integer between ${min} and ${max}`);
  }
  return value;
}

function checkPort(what, port) {
  return checkInt(what, port, 1, 65535);
}

function checkFn(what, fn) {
  if (typeof fn !== 'function') {
    throw new TypeError(`${what} must be a function`);
  }
  return fn;
}

function checkOptionalFn(what, fn) {
  if (fn === null || fn === undefined) return null;
  return checkFn(what, fn);
}

function toPayload(what, value) {
  if (Buffer.isBuffer(value) || typeof value === 'string') return value;
  if (value instanceof Uint8Array) {
    return Buffer.from(value.buffer, value.byteOffset, value.byteLength);
  }
  throw new TypeError(`${what} must be a string, Buffer, or Uint8Array`);
}

function toOptionalPayload(what, value) {
  if (value === null || value === undefined) return null;
  return toPayload(what, value);
}

function unwrapAppHandle(app) {
  if (app instanceof RealtimeApp) return app[HANDLE];
  return app;
}

/** Sync server-side WebSocket connection passed to addWsRoute handlers. */
class SyncWebSocketConnection {
  #handle;
  #done = false;

  constructor(handle, req) {
    this.#handle = handle;
    this.req = req || null;
  }

  get request() {
    return native.wsSyncRequest(this.#handle);
  }

  send(opcode, data) {
    if (this.#done) throw new Error('sync WebSocket connection is closed');
    checkInt('opcode', opcode, 0, 0x0f);
    return native.wsSyncSend(this.#handle, opcode, toPayload('data', data));
  }

  sendText(text) {
    return this.send(WS_OPCODE.TEXT, checkText('text', text));
  }

  sendBinary(data) {
    return this.send(WS_OPCODE.BINARY, data);
  }

  receive() {
    if (this.#done) throw new Error('sync WebSocket connection is closed');
    return native.wsSyncReceive(this.#handle);
  }

  close() {
    if (!this.#done) native.wsSyncClose(this.#handle);
  }

  done() {
    if (this.#done) return;
    this.#done = true;
    native.wsSyncDone(this.#handle);
  }
}

/** Non-blocking reactor WebSocket connection passed to addWsAsyncRoute handlers. */
class AsyncWebSocketConnection {
  #handle;

  constructor(handle, req) {
    this.#handle = handle;
    this.req = req || null;
  }

  get request() {
    return native.wsAsyncRequest(this.#handle);
  }

  send(opcode, data) {
    checkInt('opcode', opcode, 0, 0x0f);
    return native.wsAsyncSend(this.#handle, opcode, toPayload('data', data));
  }

  sendText(text) {
    return this.send(WS_OPCODE.TEXT, checkText('text', text));
  }

  sendBinary(data) {
    return this.send(WS_OPCODE.BINARY, data);
  }

  close() {
    return native.wsAsyncClose(this.#handle);
  }
}

/** Live Server-Sent Events stream passed to addSseRoute handlers. */
class SseStream {
  #handle;
  #closed = false;

  constructor(handle, req) {
    this.#handle = handle;
    this.req = req || null;
  }

  get closed() {
    return this.#closed;
  }

  send(event, data, id = null, retryMs = -1) {
    if (this.#closed) return false;
    checkInt('retryMs', retryMs, -1);
    return native.sseStreamSend(
      this.#handle,
      checkOptionalText('event', event),
      checkOptionalText('id', id),
      retryMs,
      checkOptionalText('data', data),
    );
  }

  comment(text) {
    if (this.#closed) return false;
    return native.sseStreamComment(this.#handle, checkText('comment', text));
  }

  write(ev) {
    if (this.#closed) return false;
    if (!ev || typeof ev !== 'object' || Array.isArray(ev)) {
      throw new TypeError('event must be an object');
    }
    return native.sseStreamWrite(this.#handle, ev);
  }

  close() {
    if (this.#closed) return;
    this.#closed = true;
    native.sseStreamClose(this.#handle);
  }
}

/** Server-side gRPC streaming call passed to addGrpcStream handlers. */
class GrpcServerStream {
  #handle;
  #closed = false;

  constructor(handle, req) {
    this.#handle = handle;
    this.req = req || null;
  }

  get closed() {
    return this.#closed;
  }

  recv() {
    if (this.#closed) throw new Error('gRPC stream is closed');
    return native.grpcStreamRecv(this.#handle);
  }

  send(payload) {
    if (this.#closed) throw new Error('gRPC stream is closed');
    return native.grpcStreamSend(this.#handle, toPayload('payload', payload));
  }

  cancelled() {
    return this.#closed ? true : native.grpcStreamCancelled(this.#handle);
  }

  deadlineRemainingMs() {
    return this.#closed ? 0n : native.grpcStreamDeadlineRemainingMs(this.#handle);
  }

  setRetryPushback(ms) {
    if (this.#closed) throw new Error('gRPC stream is closed');
    checkInt('ms', ms, -(2 ** 31), MAX_INT32);
    native.grpcStreamSetRetryPushback(this.#handle, ms);
  }

  close(status = GRPC_STATUS.OK, message = null) {
    if (this.#closed) return;
    this.#closed = true;
    checkInt('status', status, 0, 16);
    native.grpcStreamClose(this.#handle, status, checkOptionalText('message', message));
  }
}

/** Server-side WebTransport session handle. */
class WebTransportSession {
  #handle;

  constructor(handle) {
    this.#handle = handle;
  }

  openBidiStream() {
    return native.wtOpenBidiStream(this.#handle);
  }

  openUniStream() {
    return native.wtOpenUniStream(this.#handle);
  }

  sendDatagram(data) {
    return native.wtSendDatagram(this.#handle, toPayload('data', data));
  }

  maxDatagramSize() {
    return native.wtMaxDatagramSize(this.#handle);
  }

  close(code = 0, reason = null) {
    if (typeof code === 'bigint') {
      if (code < 0n || code > 0xffffffffffffffffn) {
        throw new RangeError('code must fit in uint64');
      }
    } else {
      checkInt('code', code, 0, Number.MAX_SAFE_INTEGER);
    }
    return native.wtCloseSession(this.#handle, code, checkOptionalText('reason', reason));
  }
}

/** Server-side WebTransport stream handle. */
class WebTransportStream {
  #handle;

  constructor(handle) {
    this.#handle = handle;
  }

  read(maxBytes = 65536) {
    checkInt('maxBytes', maxBytes, 1, 16 * 1024 * 1024);
    return native.wtStreamRead(this.#handle, maxBytes);
  }

  write(data) {
    return native.wtStreamWrite(this.#handle, toPayload('data', data));
  }

  flush() {
    return native.wtStreamFlush(this.#handle);
  }

  close() {
    return native.wtStreamClose(this.#handle);
  }
}

/* --- App integration helpers ---------------------------------------------- */

function rdbmsMountRuntime(app, provider, port) {
  checkInt('provider', provider, RDBMS_PROVIDER.NONE, RDBMS_PROVIDER.MSSQL);
  checkPort('port', port);
  return native.appRdbmsMountRuntime(unwrapAppHandle(app), provider, port);
}

function dispatchMemory(app, rawRequest) {
  return native.appDispatchMemory(unwrapAppHandle(app), toPayload('rawRequest', rawRequest));
}

function setErrorHandler(app, handler) {
  const fn = checkOptionalFn('handler', handler);
  if (!fn) {
    native.appSetErrorHandler(unwrapAppHandle(app), null);
    return;
  }
  native.appSetErrorHandler(unwrapAppHandle(app), (req, status, replyHandle) => {
    let finished = false;
    const reply = (body, nextStatus = status, contentType = null) => {
      if (finished) return;
      finished = true;
      native.errReplyFinish(
        replyHandle,
        checkInt('status', nextStatus, 100, 599),
        toPayload('body', body),
        checkOptionalText('contentType', contentType),
      );
    };
    try {
      const result = fn(req, status, reply);
      if (!finished && result !== undefined && result !== null) {
        if (typeof result === 'object' && !Buffer.isBuffer(result) && 'body' in result) {
          reply(result.body, result.status ?? status, result.contentType ?? null);
        } else {
          reply(result, status, null);
        }
      }
    } catch {
      if (!finished) reply('Internal Server Error', 500, 'text/plain');
    }
  });
}

function mountGraphqlWs(app, path, graphqlWsHandle) {
  nonEmpty('path', path);
  native.appGraphqlWs(unwrapAppHandle(app), path, unwrapGraphqlWsHandle(graphqlWsHandle));
}

function addWsRoute(app, path, handler, opts = 0) {
  nonEmpty('path', path);
  checkFn('handler', handler);
  checkInt('opts', opts, 0, 0xffffffff);
  native.appWs(unwrapAppHandle(app), path, (connHandle, req) => {
    const conn = new SyncWebSocketConnection(connHandle, req);
    try {
      const ret = handler(conn, req);
      if (ret && typeof ret.then === 'function') {
        ret.then(() => conn.done(), () => conn.done());
      }
    } catch {
      conn.done();
    }
  }, opts);
}

function addWsAsyncRoute(app, path, handlers) {
  nonEmpty('path', path);
  if (!handlers || typeof handlers !== 'object') {
    throw new TypeError('handlers must be an object with onMessage');
  }
  const onOpen = checkOptionalFn('handlers.onOpen', handlers.onOpen);
  const onMessage = checkFn('handlers.onMessage', handlers.onMessage);
  const onClose = checkOptionalFn('handlers.onClose', handlers.onClose);
  const conns = new WeakMap();

  const wrap = (connHandle, req = null) => {
    let conn = conns.get(connHandle);
    if (!conn) {
      conn = new AsyncWebSocketConnection(connHandle, req);
      conns.set(connHandle, conn);
    }
    return conn;
  };

  native.appWsAsync(unwrapAppHandle(app), path, (kind, connHandle, a, b, c) => {
    if (kind === 'open') {
      const conn = wrap(connHandle, a);
      if (onOpen) onOpen(conn, a);
    } else if (kind === 'message') {
      const conn = wrap(connHandle);
      onMessage(conn, { fin: a, opcode: b, payload: c });
    } else if (kind === 'close') {
      const conn = wrap(connHandle);
      if (onClose) onClose(conn);
    }
  });
}

function addSseRoute(app, path, handler) {
  nonEmpty('path', path);
  checkFn('handler', handler);
  native.appSseRoute(unwrapAppHandle(app), path, (req, streamHandle) => {
    const stream = new SseStream(streamHandle, req);
    try {
      const ret = handler(req, stream);
      if (ret && typeof ret.catch === 'function') {
        ret.catch(() => stream.close());
      }
    } catch {
      stream.close();
    }
  });
}

function addGrpcUnary(app, service, method, handler) {
  nonEmpty('service', service);
  nonEmpty('method', method);
  checkFn('handler', handler);
  return native.appGrpcUnary(unwrapAppHandle(app), service, method, (req, msg, replyHandle) => {
    let finished = false;
    const reply = (payload, status = GRPC_STATUS.OK, message = null) => {
      if (finished) return;
      finished = true;
      checkInt('status', status, 0, 16);
      native.grpcUnaryReply(
        replyHandle,
        status,
        checkOptionalText('message', message),
        toOptionalPayload('payload', payload),
      );
    };
    try {
      const ret = handler(req, msg, reply);
      if (ret && typeof ret.catch === 'function') {
        ret.catch((err) => {
          if (!finished) reply(null, GRPC_STATUS.INTERNAL, err && err.message ? err.message : 'error');
        });
      }
    } catch (err) {
      if (!finished) reply(null, GRPC_STATUS.INTERNAL, err && err.message ? err.message : 'error');
    }
  });
}

function addGrpcStream(app, service, method, handler) {
  nonEmpty('service', service);
  nonEmpty('method', method);
  checkFn('handler', handler);
  return native.appGrpcStream(unwrapAppHandle(app), service, method, (req, streamHandle) => {
    const stream = new GrpcServerStream(streamHandle, req);
    try {
      const ret = handler(req, stream);
      if (ret && typeof ret.then === 'function') {
        ret.then(
          () => stream.close(GRPC_STATUS.OK),
          (err) => stream.close(GRPC_STATUS.INTERNAL, err && err.message ? err.message : 'error'),
        );
      }
    } catch (err) {
      stream.close(GRPC_STATUS.INTERNAL, err && err.message ? err.message : 'error');
    }
  });
}

function cloneGrpcRoutes(dstApp, srcApp) {
  return native.appGrpcRoutesClone(unwrapAppHandle(dstApp), unwrapAppHandle(srcApp));
}

function destroyGrpcRoutes(app) {
  native.appGrpcRoutesDestroy(unwrapAppHandle(app));
}

function useWebTransport(app, handler) {
  const fn = checkOptionalFn('handler', handler);
  if (!fn) {
    native.appUseWebTransport(unwrapAppHandle(app), null);
    return;
  }
  native.appUseWebTransport(unwrapAppHandle(app), (req, sessionHandle, replyHandle) => {
    const session = new WebTransportSession(sessionHandle);
    let finished = false;
    const reply = (status = 200) => {
      if (finished) return;
      finished = true;
      native.wtSessionReply(replyHandle, checkInt('status', status, 100, 599));
    };
    try {
      const ret = fn(req, session, reply);
      if (!finished && typeof ret === 'number') reply(ret);
    } catch {
      if (!finished) reply(500);
    }
  });
}

function setWebTransportNewStreamHandler(app, handler) {
  const fn = checkOptionalFn('handler', handler);
  if (!fn) {
    native.appWebTransportSetNewStreamHandler(unwrapAppHandle(app), null);
    return;
  }
  native.appWebTransportSetNewStreamHandler(unwrapAppHandle(app), (streamHandle) => {
    fn(new WebTransportStream(streamHandle));
  });
}

/**
 * Convenience wrapper around a native CWIST App handle exposing Wave 3.5
 * server-side realtime, gRPC, WebTransport, SSE, RDBMS mount, and in-memory
 * dispatch APIs without modifying index.js.
 */
class RealtimeApp {
  #handle;

  constructor(handle = native.createApp()) {
    this.#handle = handle;
    this[HANDLE] = handle;
  }

  get handle() {
    return this.#handle;
  }

  rdbmsMountRuntime(provider, port) {
    return rdbmsMountRuntime(this, provider, port);
  }

  dispatchMemory(rawRequest) {
    return dispatchMemory(this, rawRequest);
  }

  setErrorHandler(handler) {
    setErrorHandler(this, handler);
    return this;
  }

  mountGraphqlWs(path, graphqlWsHandle) {
    mountGraphqlWs(this, path, graphqlWsHandle);
    return this;
  }

  ws(path, handler, opts = 0) {
    addWsRoute(this, path, handler, opts);
    return this;
  }

  wsAsync(path, handlers) {
    addWsAsyncRoute(this, path, handlers);
    return this;
  }

  sse(path, handler) {
    addSseRoute(this, path, handler);
    return this;
  }

  grpcUnary(service, method, handler) {
    return addGrpcUnary(this, service, method, handler);
  }

  grpcStream(service, method, handler) {
    return addGrpcStream(this, service, method, handler);
  }

  cloneGrpcRoutesFrom(srcApp) {
    return cloneGrpcRoutes(this, srcApp);
  }

  destroyGrpcRoutes() {
    destroyGrpcRoutes(this);
  }

  useWebTransport(handler) {
    useWebTransport(this, handler);
    return this;
  }

  setWebTransportNewStreamHandler(handler) {
    setWebTransportNewStreamHandler(this, handler);
    return this;
  }
}

module.exports = {
  RDBMS_PROVIDER,
  ENDPOINT_OPTS,
  WS_OPCODE,
  GRPC_STATUS,
  SyncWebSocketConnection,
  AsyncWebSocketConnection,
  SseStream,
  GrpcServerStream,
  WebTransportSession,
  WebTransportStream,
  RealtimeApp,
  rdbmsMountRuntime,
  dispatchMemory,
  setErrorHandler,
  mountGraphqlWs,
  addWsRoute,
  addWsAsyncRoute,
  addSseRoute,
  addGrpcUnary,
  addGrpcStream,
  cloneGrpcRoutes,
  destroyGrpcRoutes,
  useWebTransport,
  setWebTransportNewStreamHandler,
};
