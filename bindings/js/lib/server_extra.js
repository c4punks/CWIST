'use strict';

const native = require('./native');

const handles = new WeakMap();

const HTTP_METHODS = Object.freeze({
  GET: 0,
  POST: 1,
  PUT: 2,
  DELETE: 3,
  PATCH: 4,
  HEAD: 5,
  OPTIONS: 6,
  CONNECT: 7,
  UNKNOWN: 8,
});

const LOG_FORMAT = Object.freeze({
  COMMON: 0,
  COMBINED: 1,
  JSON: 2,
});

const HEALTH_STATUS = Object.freeze({
  OK: 0,
  DEGRADED: 1,
  FAIL: 2,
});

const HEALTHZ_KIND = Object.freeze({
  LIVENESS: 1,
  READINESS: 2,
  ALL: 3,
});

function getHandle(obj, Ctor, label) {
  if (!(obj instanceof Ctor)) {
    throw new TypeError(`expected ${label}`);
  }
  return handles.get(obj);
}

function getOptionalHandle(obj, Ctor, label) {
  if (obj === null || obj === undefined) return null;
  return getHandle(obj, Ctor, label);
}

function toBuffer(input, label) {
  if (Buffer.isBuffer(input)) return input;
  if (typeof input === 'string') return Buffer.from(input, 'utf8');
  if (input instanceof Uint8Array) {
    return Buffer.from(input.buffer, input.byteOffset, input.byteLength);
  }
  throw new TypeError(`${label} must be a string, Buffer, or Uint8Array`);
}

function checkText(value, label) {
  if (typeof value !== 'string') throw new TypeError(`${label} must be a string`);
  if (value.includes('\0')) throw new TypeError(`${label} must not contain a NUL character`);
  return value;
}

function checkOptionalText(value, label) {
  if (value === null || value === undefined) return null;
  return checkText(value, label);
}

function checkBool(value, label) {
  if (typeof value !== 'boolean') throw new TypeError(`${label} must be a boolean`);
  return value;
}

function checkUint32(value, label) {
  if (!Number.isInteger(value) || value < 0 || value > 0xffffffff) {
    throw new RangeError(`${label} must be a non-negative 32-bit integer`);
  }
  return value;
}

function checkInt32(value, label) {
  if (!Number.isInteger(value) || value < -2147483648 || value > 2147483647) {
    throw new RangeError(`${label} must be a 32-bit integer`);
  }
  return value;
}

function checkPort(value, label) {
  if (!Number.isInteger(value) || value < 0 || value > 65535) {
    throw new RangeError(`${label} must be between 0 and 65535`);
  }
  return value;
}

function checkMethod(method) {
  if (typeof method === 'string') {
    const id = HTTP_METHODS[method.toUpperCase()];
    if (id === undefined) throw new RangeError(`unknown HTTP method: ${method}`);
    return id;
  }
  if (!Number.isInteger(method) || method < 0 || method > HTTP_METHODS.UNKNOWN) {
    throw new RangeError('method must be a valid HTTP method');
  }
  return method;
}

function checkNonNegativeIntOrBigInt(value, label) {
  if (typeof value === 'bigint') {
    if (value < 0n || value > 0xffffffffffffffffn) {
      throw new RangeError(`${label} must be between 0 and 2^64 - 1`);
    }
    return value;
  }
  if (!Number.isSafeInteger(value) || value < 0) {
    throw new RangeError(`${label} must be a non-negative safe integer or BigInt`);
  }
  return value;
}

function checkStringArray(value, label) {
  if (!Array.isArray(value)) throw new TypeError(`${label} must be an array of strings`);
  for (let i = 0; i < value.length; i += 1) {
    checkText(value[i], `${label}[${i}]`);
  }
  return value;
}

/* --- HTTP request/response wrappers --------------------------------------- */

class HttpRequest {
  #handle;

  constructor(handle) {
    this.#handle = handle;
    handles.set(this, handle);
  }

  static create() {
    return new HttpRequest(native.httpRequestCreate());
  }

  static parse(raw) {
    const h = native.httpParseRequest(checkText(raw, 'raw'));
    return h ? new HttpRequest(h) : null;
  }

  static parseLen(buf) {
    const h = native.httpParseRequestLen(toBuffer(buf, 'buf'));
    return h ? new HttpRequest(h) : null;
  }

  info() {
    return native.httpRequestInfo(this.#handle);
  }

  addHeader(key, value) {
    return native.httpRequestAddHeader(
      this.#handle,
      checkText(key, 'key'),
      checkText(value, 'value'),
    );
  }

  removeHeader(key) {
    return native.httpRequestRemoveHeader(this.#handle, checkText(key, 'key'));
  }

  header(name) {
    return native.httpRequestHeader(this.#handle, checkText(name, 'name'));
  }

  queryParam(name) {
    return native.httpRequestQueryParam(this.#handle, checkText(name, 'name'));
  }

  pathParam(name) {
    return native.httpRequestPathParam(this.#handle, checkText(name, 'name'));
  }

  app() {
    const h = native.httpRequestApp(this.#handle);
    return h ? new ExtraApp(h) : null;
  }

  db() {
    return native.httpRequestDb(this.#handle);
  }

  clientIp() {
    return native.httpRequestClientIp(this.#handle);
  }

  wantsFragment() {
    return native.httpRequestWantsFragment(this.#handle);
  }

  fragmentTarget() {
    return native.httpRequestFragmentTarget(this.#handle);
  }

  setStreamPriority(priority) {
    return native.http3SetStreamPriority(this.#handle, checkUint32(priority, 'priority'));
  }

  bindJson(schema) {
    return native.appReqBindJson(this.#handle, schema);
  }

  bindForm(schema) {
    return native.appReqBindForm(this.#handle, schema);
  }

  bindQuery(schema) {
    return native.appReqBindQuery(this.#handle, schema);
  }

  bindJsonOr400(res, schema) {
    return native.appReqBindJsonOr400(
      this.#handle,
      getHandle(res, HttpResponse, 'HttpResponse'),
      schema,
    );
  }

  bindQueryOr400(res, schema) {
    return native.appReqBindQueryOr400(
      this.#handle,
      getHandle(res, HttpResponse, 'HttpResponse'),
      schema,
    );
  }

  jwtClaims() {
    const json = native.mwJwtGetClaims(this.#handle);
    return json ? JSON.parse(json) : null;
  }

  otelTraceId() {
    return native.mwOtelGetTraceId(this.#handle);
  }

  destroy() {
    native.httpRequestDestroy(this.#handle);
  }
}

class HttpResponse {
  #handle;

  constructor(handle) {
    this.#handle = handle;
    handles.set(this, handle);
  }

  static create() {
    return new HttpResponse(native.httpResponseCreate());
  }

  static createInArena(generationBytes = 0) {
    return new HttpResponse(
      native.httpResponseCreateInArena(checkUint32(generationBytes, 'generationBytes')),
    );
  }

  get status() {
    return native.httpResponseStatus(this.#handle);
  }

  setStatus(status) {
    const code = checkInt32(status, 'status');
    if (code < 100 || code > 599) {
      throw new RangeError('status must be an HTTP status code between 100 and 599');
    }
    native.httpResponseSetStatus(this.#handle, code);
  }

  addHeader(key, value) {
    return native.httpResponseAddHeader(
      this.#handle,
      checkText(key, 'key'),
      checkText(value, 'value'),
    );
  }

  removeHeader(key) {
    return native.httpResponseRemoveHeader(this.#handle, checkText(key, 'key'));
  }

  header(name) {
    return native.httpResponseHeader(this.#handle, checkText(name, 'name'));
  }

  setBody(data) {
    return native.httpResponseSetBody(this.#handle, toBuffer(data, 'data'));
  }

  body() {
    return native.httpResponseBody(this.#handle);
  }

  setBodyPtr(data) {
    native.httpResponseSetBodyPtr(this.#handle, toBuffer(data, 'data'));
  }

  setBodyPtrManaged(data) {
    native.httpResponseSetBodyPtrManaged(this.#handle, toBuffer(data, 'data'));
  }

  setAltSvc(value) {
    native.httpResponseSetAltSvc(this.#handle, checkOptionalText(value, 'value'));
  }

  addSecurityHeaders() {
    native.httpResponseAddSecurityHeaders(this.#handle);
  }

  addHsts() {
    native.httpResponseAddHsts(this.#handle);
  }

  setHtml(element, document = true) {
    return native.httpResponseSetHtml(this.#handle, element, checkBool(document, 'document'));
  }

  setView(req, content, layoutTag = null) {
    return native.httpResponseSetView(
      getHandle(req, HttpRequest, 'HttpRequest'),
      this.#handle,
      content,
      checkOptionalText(layoutTag, 'layoutTag'),
    );
  }

  addOob(req, element) {
    return native.httpResponseAddOob(
      getHandle(req, HttpRequest, 'HttpRequest'),
      this.#handle,
      element,
    );
  }

  htmlRedirect(req, location) {
    return native.httpResponseHtmlRedirect(
      getHandle(req, HttpRequest, 'HttpRequest'),
      this.#handle,
      checkText(location, 'location'),
    );
  }

  sendFile(filePath, contentTypeHint = null) {
    return native.httpResponseSendFile(
      this.#handle,
      checkText(filePath, 'filePath'),
      checkOptionalText(contentTypeHint, 'contentTypeHint'),
    );
  }

  serialize() {
    return native.httpResponseSerialize(this.#handle);
  }

  serializeHeaders() {
    return native.httpResponseSerializeHeaders(this.#handle);
  }

  stringify() {
    return native.httpResponseStringify(this.#handle);
  }

  streamBegin() {
    return native.httpResponseStreamBegin(this.#handle);
  }

  streamWrite(chunk) {
    return native.httpResponseStreamWrite(this.#handle, toBuffer(chunk, 'chunk'));
  }

  streamEnd() {
    return native.httpResponseStreamEnd(this.#handle);
  }

  serveMetrics() {
    native.metricsServeHttp(this.#handle);
  }

  serveHealthz() {
    native.appHealthz(this.#handle);
  }

  destroy() {
    native.httpResponseDestroy(this.#handle);
  }
}

const httpExtra = {
  METHODS: HTTP_METHODS,
  HttpRequest,
  HttpResponse,
  formatDate(epochSeconds) {
    if (typeof epochSeconds !== 'number' || !Number.isSafeInteger(epochSeconds)) {
      throw new RangeError('epochSeconds must be a safe integer');
    }
    return native.httpFormatDate(epochSeconds);
  },
  parseDate(dateStr) {
    return native.httpParseDate(checkText(dateStr, 'dateStr'));
  },
  stringToMethodLen(method) {
    return native.httpStringToMethodLen(checkText(method, 'method'));
  },
  parseRequest(raw) {
    return HttpRequest.parse(raw);
  },
  parseRequestLen(buf) {
    return HttpRequest.parseLen(buf);
  },
  createRequest() {
    return HttpRequest.create();
  },
  createResponse() {
    return HttpResponse.create();
  },
  createResponseInArena(generationBytes = 0) {
    return HttpResponse.createInArena(generationBytes);
  },
  continuationShedCount() {
    return native.httpContinuationShedCount();
  },
  inflightCount() {
    return native.httpInflightCount();
  },
};

/* --- HTTPS context & metrics ---------------------------------------------- */

class HttpsContext {
  #handle;

  constructor(handle) {
    this.#handle = handle;
    handles.set(this, handle);
  }

  static init(certPath, keyPath) {
    return new HttpsContext(
      native.httpsInitContext(checkText(certPath, 'certPath'), checkText(keyPath, 'keyPath')),
    );
  }

  static initWithOptions(certPath, keyPath, options = {}) {
    const { enableHttp2 = false, enableHttp3 = false, app = null } = options;
    return new HttpsContext(
      native.httpsInitContextWithOptions(
        checkText(certPath, 'certPath'),
        checkText(keyPath, 'keyPath'),
        checkBool(enableHttp2, 'enableHttp2'),
        checkBool(enableHttp3, 'enableHttp3'),
        getOptionalHandle(app, ExtraApp, 'ExtraApp'),
      ),
    );
  }

  reload(certPath, keyPath, app = null) {
    return native.httpsReloadContext(
      this.#handle,
      checkText(certPath, 'certPath'),
      checkText(keyPath, 'keyPath'),
      getOptionalHandle(app, ExtraApp, 'ExtraApp'),
    );
  }

  addSniCert(hostname, certPath, keyPath) {
    return native.httpsAddSniCert(
      this.#handle,
      checkText(hostname, 'hostname'),
      checkText(certPath, 'certPath'),
      checkText(keyPath, 'keyPath'),
    );
  }

  setClientCa(caFile, requireClientCert = true) {
    return native.httpsSetClientCa(
      this.#handle,
      checkText(caFile, 'caFile'),
      checkBool(requireClientCert, 'requireClientCert'),
    );
  }

  setOcspResponse(der = null) {
    const buf = der === null || der === undefined ? null : toBuffer(der, 'der');
    return native.httpsSetOcspResponse(this.#handle, buf);
  }

  setTicketRotationSec(intervalSec) {
    return native.httpsSetTicketRotationSec(
      this.#handle,
      checkNonNegativeIntOrBigInt(intervalSec, 'intervalSec'),
    );
  }

  rotateTicketKey() {
    return native.httpsRotateTicketKey(this.#handle);
  }

  destroy() {
    native.httpsDestroyContext(this.#handle);
  }
}

const httpsExtra = {
  HttpsContext,
  initContext(certPath, keyPath) {
    return HttpsContext.init(certPath, keyPath);
  },
  initContextWithOptions(certPath, keyPath, options) {
    return HttpsContext.initWithOptions(certPath, keyPath, options);
  },
  idleTimeoutMs() {
    return native.httpsIdleTimeoutMs();
  },
  pendingHandshakes() {
    return native.httpsPendingHandshakes();
  },
  tlsMetrics() {
    return native.httpsTlsMetrics();
  },
};

/* --- HTTP/2 flow control -------------------------------------------------- */

class Http2StreamFlowControl {
  #handle;

  constructor(streamId, initialWindow, maxWindow) {
    this.#handle = native.h2StreamFlowControlCreate(
      checkUint32(streamId, 'streamId'),
      checkUint32(initialWindow, 'initialWindow'),
      checkUint32(maxWindow, 'maxWindow'),
    );
    handles.set(this, this.#handle);
  }

  state() {
    return native.h2StreamFlowControlState(this.#handle);
  }

  receive(bytes) {
    return native.h2StreamFlowControlReceive(this.#handle, checkUint32(bytes, 'bytes'));
  }

  consume(bytes) {
    native.h2StreamFlowControlConsume(this.#handle, checkUint32(bytes, 'bytes'));
  }

  maybeWindowUpdate(connFc, nowUs = 0, force = false) {
    return native.h2StreamFlowControlMaybeWindowUpdate(
      getHandle(connFc, Http2FlowControl, 'Http2FlowControl'),
      this.#handle,
      checkNonNegativeIntOrBigInt(nowUs, 'nowUs'),
      checkBool(force, 'force'),
    );
  }

  addSendWindow(increment) {
    native.h2StreamFlowControlAddSendWindow(this.#handle, checkUint32(increment, 'increment'));
  }

  addSendWindowChecked(increment) {
    return native.h2StreamFlowControlAddSendWindowChecked(
      this.#handle,
      checkUint32(increment, 'increment'),
    );
  }

  adjustSendWindow(delta) {
    native.h2StreamFlowControlAdjustSendWindow(this.#handle, checkInt32(delta, 'delta'));
  }
}

class Http2FlowControl {
  #handle;

  constructor(initialWindow, maxWindow) {
    this.#handle = native.h2FlowControlCreate(
      checkUint32(initialWindow, 'initialWindow'),
      checkUint32(maxWindow, 'maxWindow'),
    );
    handles.set(this, this.#handle);
  }

  state() {
    return native.h2FlowControlState(this.#handle);
  }

  updateRtt(rttSampleUs) {
    native.h2FlowControlUpdateRtt(
      this.#handle,
      checkNonNegativeIntOrBigInt(rttSampleUs, 'rttSampleUs'),
    );
  }

  receive(bytes) {
    return native.h2FlowControlReceive(this.#handle, checkUint32(bytes, 'bytes'));
  }

  consume(bytes) {
    native.h2FlowControlConsume(this.#handle, checkUint32(bytes, 'bytes'));
  }

  maybeWindowUpdate(nowUs = 0, force = false) {
    return native.h2FlowControlMaybeWindowUpdate(
      this.#handle,
      checkNonNegativeIntOrBigInt(nowUs, 'nowUs'),
      checkBool(force, 'force'),
    );
  }

  addSendWindow(increment) {
    native.h2FlowControlAddSendWindow(this.#handle, checkUint32(increment, 'increment'));
  }

  addSendWindowChecked(increment) {
    return native.h2FlowControlAddSendWindowChecked(
      this.#handle,
      checkUint32(increment, 'increment'),
    );
  }

  pacingAllowance(streamFc, requested, nowUs = 0) {
    return native.h2FlowControlPacingAllowance(
      this.#handle,
      getOptionalHandle(streamFc, Http2StreamFlowControl, 'Http2StreamFlowControl'),
      checkNonNegativeIntOrBigInt(requested, 'requested'),
      checkNonNegativeIntOrBigInt(nowUs, 'nowUs'),
    );
  }

  reserveSend(streamFc, bytes, nowUs = 0) {
    return native.h2FlowControlReserveSend(
      this.#handle,
      getHandle(streamFc, Http2StreamFlowControl, 'Http2StreamFlowControl'),
      checkUint32(bytes, 'bytes'),
      checkNonNegativeIntOrBigInt(nowUs, 'nowUs'),
    );
  }
}

const http2FlowControl = {
  Http2FlowControl,
  Http2StreamFlowControl,
  create(initialWindow, maxWindow) {
    return new Http2FlowControl(initialWindow, maxWindow);
  },
  createStream(streamId, initialWindow, maxWindow) {
    return new Http2StreamFlowControl(streamId, initialWindow, maxWindow);
  },
};

/* --- HTTP/3 server context & config --------------------------------------- */

class Http3Context {
  #handle;

  constructor(handle) {
    this.#handle = handle;
    handles.set(this, handle);
  }

  static init(certPath, keyPath) {
    return new Http3Context(
      native.http3InitContext(checkText(certPath, 'certPath'), checkText(keyPath, 'keyPath')),
    );
  }

  static initEphemeral() {
    return new Http3Context(native.http3InitContextEphemeral());
  }

  reload(certPath, keyPath) {
    return native.http3ReloadContext(
      this.#handle,
      checkText(certPath, 'certPath'),
      checkText(keyPath, 'keyPath'),
    );
  }

  lastCloseError() {
    return native.http3LastCloseError(this.#handle);
  }

  setDatagramEnabled(enabled) {
    native.http3SetDatagramEnabled(this.#handle, checkBool(enabled, 'enabled'));
  }

  setEarlyData(enabled) {
    native.http3SetEarlyData(this.#handle, checkBool(enabled, 'enabled'));
  }

  setPushEnabled(enabled) {
    native.http3SetPushEnabled(this.#handle, checkBool(enabled, 'enabled'));
  }

  setHandshakeTimeout(ms) {
    native.http3SetHandshakeTimeout(this.#handle, checkInt32(ms, 'ms'));
  }

  setIdleTimeout(ms) {
    native.http3SetIdleTimeout(this.#handle, checkInt32(ms, 'ms'));
  }

  setNoprogressTimeout(ms) {
    native.http3SetNoprogressTimeout(this.#handle, checkInt32(ms, 'ms'));
  }

  setPingPeriod(ms) {
    native.http3SetPingPeriod(this.#handle, checkInt32(ms, 'ms'));
  }

  destroy() {
    native.http3DestroyContext(this.#handle);
  }
}

const http3Extra = {
  Http3Context,
  initContext(certPath, keyPath) {
    return Http3Context.init(certPath, keyPath);
  },
  initContextEphemeral() {
    return Http3Context.initEphemeral();
  },
};

/* --- Healthz & metrics extras --------------------------------------------- */

const healthzExtra = {
  STATUS: HEALTH_STATUS,
  KIND: HEALTHZ_KIND,
  registerEx(name, status, message = null) {
    return native.healthzRegisterEx(
      checkText(name, 'name'),
      checkInt32(status, 'status'),
      checkOptionalText(message, 'message'),
    );
  },
  addProbeEx(name, status, flags = HEALTHZ_KIND.ALL) {
    return native.healthzAddProbeEx(
      checkText(name, 'name'),
      checkInt32(status, 'status'),
      checkInt32(flags, 'flags'),
    );
  },
  run() {
    return native.healthzRun();
  },
  checkKind(kind = HEALTHZ_KIND.ALL) {
    return native.healthzCheckKind(checkInt32(kind, 'kind'));
  },
};

const metricsExtra = {
  observeLd(id, value) {
    if (typeof value !== 'number') throw new TypeError('value must be a number');
    native.metricObserveLd(checkInt32(id, 'id'), value);
  },
  setLd(id, value) {
    if (typeof value !== 'number') throw new TypeError('value must be a number');
    native.metricSetLd(checkInt32(id, 'id'), value);
  },
  serveHttp(res) {
    native.metricsServeHttp(getHandle(res, HttpResponse, 'HttpResponse'));
  },
};

/* --- Middleware ----------------------------------------------------------- */

class Middleware {
  #handle;

  constructor(handle) {
    this.#handle = handle;
    handles.set(this, handle);
  }
}

function wrapMw(h) {
  return h ? new Middleware(h) : null;
}

const middleware = {
  LOG_FORMAT,
  Middleware,
  accessLog(format = LOG_FORMAT.COMMON) {
    return wrapMw(native.mwAccessLog(checkInt32(format, 'format')));
  },
  compress(minBodySize = 1024) {
    return wrapMw(native.mwCompress(checkNonNegativeIntOrBigInt(minBodySize, 'minBodySize')));
  },
  compressEx(minBodySize = 1024) {
    return wrapMw(native.mwCompressEx(checkNonNegativeIntOrBigInt(minBodySize, 'minBodySize')));
  },
  cors() {
    return wrapMw(native.mwCors());
  },
  corsAllowOrigin(origin) {
    return wrapMw(native.mwCorsAllowOrigin(checkText(origin, 'origin')));
  },
  corsConfig(options = {}) {
    const {
      origins = [],
      allowCredentials = false,
      methods = null,
      headers = null,
      maxAgeSeconds = -1,
    } = options;
    return wrapMw(
      native.mwCorsConfig(
        checkStringArray(origins, 'origins'),
        checkBool(allowCredentials, 'allowCredentials'),
        checkOptionalText(methods, 'methods'),
        checkOptionalText(headers, 'headers'),
        checkInt32(maxAgeSeconds, 'maxAgeSeconds'),
      ),
    );
  },
  csrf(app) {
    return wrapMw(native.mwCsrf(getHandle(app, ExtraApp, 'ExtraApp')));
  },
  jwtAuth(secret) {
    return wrapMw(native.mwJwtAuth(checkText(secret, 'secret')));
  },
  jwtGetClaims(req) {
    const json = native.mwJwtGetClaims(getHandle(req, HttpRequest, 'HttpRequest'));
    return json ? JSON.parse(json) : null;
  },
  metrics() {
    return wrapMw(native.mwMetrics());
  },
  otelGetTraceId(req) {
    return native.mwOtelGetTraceId(getHandle(req, HttpRequest, 'HttpRequest'));
  },
  otelTrace(options = {}) {
    const {
      endpoint = null,
      serviceName = null,
      queueCap = 0,
      batchSize = 0,
    } = options;
    return wrapMw(
      native.mwOtelTrace(
        checkOptionalText(endpoint, 'endpoint'),
        checkOptionalText(serviceName, 'serviceName'),
        checkNonNegativeIntOrBigInt(queueCap, 'queueCap'),
        checkNonNegativeIntOrBigInt(batchSize, 'batchSize'),
      ),
    );
  },
  rateLimitIpRedis(app, options = {}) {
    const {
      requestsPerMinute = 60,
      keyPrefix = null,
      timeoutMs = 0,
      failClosed = false,
    } = options;
    return wrapMw(
      native.mwRateLimitIpRedis(
        getHandle(app, ExtraApp, 'ExtraApp'),
        checkInt32(requestsPerMinute, 'requestsPerMinute'),
        checkOptionalText(keyPrefix, 'keyPrefix'),
        checkUint32(timeoutMs, 'timeoutMs'),
        checkBool(failClosed, 'failClosed'),
      ),
    );
  },
  rateLimitReset() {
    native.mwRateLimitReset();
  },
  requestId(headerName = null) {
    return wrapMw(native.mwRequestId(checkOptionalText(headerName, 'headerName')));
  },
  session(app) {
    return wrapMw(native.mwSession(getHandle(app, ExtraApp, 'ExtraApp')));
  },
  wafLite() {
    return wrapMw(native.mwWafLite());
  },
};

/* --- Mux router ----------------------------------------------------------- */

class MuxRoute {
  #handle;

  constructor(handle) {
    this.#handle = handle;
    handles.set(this, handle);
  }

  info() {
    return native.muxRouteInfo(this.#handle);
  }

  use(mw) {
    native.muxRouteUse(this.#handle, getHandle(mw, Middleware, 'Middleware'));
  }
}

class MuxGroup {
  #handle;

  constructor(handle) {
    this.#handle = handle;
    handles.set(this, handle);
  }

  handle(method, path, handlerName = 'ok') {
    native.muxGroupHandle(
      this.#handle,
      checkMethod(method),
      checkText(path, 'path'),
      checkText(handlerName, 'handlerName'),
    );
  }

  handleStatic(method, path, options = {}) {
    const { status = 200, contentType = 'text/plain; charset=utf-8', body = '' } = options;
    return native.muxGroupHandleEx(
      this.#handle,
      checkMethod(method),
      checkText(path, 'path'),
      checkInt32(status, 'status'),
      checkOptionalText(contentType, 'contentType'),
      toBuffer(body, 'body'),
    );
  }

  destroy() {
    native.muxGroupDestroy(this.#handle);
  }
}

class MuxRouter {
  #handle;

  constructor() {
    this.#handle = native.muxRouterCreate();
    handles.set(this, this.#handle);
  }

  handle(method, path, handlerName = 'ok') {
    native.muxHandle(
      this.#handle,
      checkMethod(method),
      checkText(path, 'path'),
      checkText(handlerName, 'handlerName'),
    );
  }

  handleStatic(method, path, options = {}) {
    const { status = 200, contentType = 'text/plain; charset=utf-8', body = '' } = options;
    return native.muxHandleEx(
      this.#handle,
      checkMethod(method),
      checkText(path, 'path'),
      checkInt32(status, 'status'),
      checkOptionalText(contentType, 'contentType'),
      toBuffer(body, 'body'),
    );
  }

  findRoute(method, path) {
    const h = native.muxFindRoute(this.#handle, checkMethod(method), checkText(path, 'path'));
    return h ? new MuxRoute(h) : null;
  }

  group(prefix) {
    return new MuxGroup(native.muxGroupCreate(this.#handle, checkText(prefix, 'prefix')));
  }

  serve(req, res) {
    return native.muxServe(
      this.#handle,
      getHandle(req, HttpRequest, 'HttpRequest'),
      getHandle(res, HttpResponse, 'HttpResponse'),
    );
  }

  destroy() {
    native.muxRouterDestroy(this.#handle);
  }
}

const mux = {
  MuxRouter,
  MuxGroup,
  MuxRoute,
  createRouter() {
    return new MuxRouter();
  },
};

/* --- Reactor -------------------------------------------------------------- */

class ReactorTimer {
  #handle;

  constructor() {
    this.#handle = native.reactorTimerCreate();
    handles.set(this, this.#handle);
  }

  arm(reactor, delayUs) {
    return native.reactorTimerArm(
      getHandle(reactor, Reactor, 'Reactor'),
      this.#handle,
      checkNonNegativeIntOrBigInt(delayUs, 'delayUs'),
    );
  }

  cancel(reactor) {
    native.reactorTimerCancel(getHandle(reactor, Reactor, 'Reactor'), this.#handle);
  }

  isArmed() {
    return native.reactorTimerArmed(this.#handle);
  }

  firedCount() {
    return native.reactorTimerFiredCount(this.#handle);
  }
}

class Reactor {
  #handle;

  constructor() {
    this.#handle = native.reactorCreate();
    handles.set(this, this.#handle);
  }

  ignoreGlobalShutdown() {
    native.reactorIgnoreGlobalShutdown(this.#handle);
  }

  start() {
    return native.reactorStart(this.#handle);
  }

  stop() {
    native.reactorStop(this.#handle);
  }

  add(fd) {
    return native.reactorAdd(this.#handle, checkInt32(fd, 'fd'));
  }

  addOut(fd) {
    return native.reactorAddOut(this.#handle, checkInt32(fd, 'fd'));
  }

  mod(fd) {
    return native.reactorMod(this.#handle, checkInt32(fd, 'fd'));
  }

  del(fd) {
    return native.reactorDel(this.#handle, checkInt32(fd, 'fd'));
  }

  post() {
    return native.reactorPost(this.#handle);
  }

  stats() {
    return native.reactorStats(this.#handle);
  }

  destroy() {
    native.reactorDestroy(this.#handle);
  }
}

const reactor = {
  Reactor,
  ReactorTimer,
  create() {
    return new Reactor();
  },
  createTimer() {
    return new ReactorTimer();
  },
};

/* --- IO Queue ------------------------------------------------------------- */

class IoQueue {
  #handle;

  constructor(capacity = 0) {
    this.#handle = native.ioQueueCreate(checkNonNegativeIntOrBigInt(capacity, 'capacity'));
    handles.set(this, this.#handle);
  }

  start() {
    return native.ioQueueStart(this.#handle);
  }

  stop() {
    native.ioQueueStop(this.#handle);
  }

  submit() {
    return native.ioQueueSubmit(this.#handle);
  }

  completedCount() {
    return native.ioQueueCompletedCount(this.#handle);
  }

  destroy() {
    native.ioQueueDestroy(this.#handle);
  }
}

const ioQueue = {
  IoQueue,
  create(capacity = 0) {
    return new IoQueue(capacity);
  },
};

/* --- Conn registry -------------------------------------------------------- */

class ConnToken {
  #handle;

  constructor(handle) {
    this.#handle = handle;
    handles.set(this, handle);
  }

  adopt() {
    return native.connRegistryAdopt(this.#handle);
  }

  untrack() {
    return native.connRegistryUntrack(this.#handle);
  }

  isClosed() {
    return native.connRegistryClosed(this.#handle);
  }
}

const connRegistry = {
  ConnToken,
  track() {
    return new ConnToken(native.connRegistryTrack());
  },
  flush() {
    native.connRegistryFlush();
  },
  sweepAll() {
    native.connRegistrySweepAll();
  },
  pendingCount() {
    return native.connRegistryPendingCount();
  },
};

/* --- Streaming request assembly ------------------------------------------- */

class StreamRequest {
  #handle;

  constructor(head) {
    this.#handle = native.streamReqBegin(toBuffer(head, 'head'));
    handles.set(this, this.#handle);
  }

  feed(chunk) {
    return native.streamReqFeed(this.#handle, toBuffer(chunk, 'chunk'));
  }

  end() {
    return native.streamReqEnd(this.#handle);
  }

  dispatch(app) {
    return native.streamReqDispatch(this.#handle, getHandle(app, ExtraApp, 'ExtraApp'));
  }

  destroy() {
    native.streamReqDestroy(this.#handle);
  }
}

const streamReq = {
  StreamRequest,
  begin(head) {
    return new StreamRequest(head);
  },
};

/* --- Sockets -------------------------------------------------------------- */

const sockets = {
  makeIpv4(address, port = 0, backlog = 128) {
    return native.makeSocketIpv4(
      checkText(address, 'address'),
      checkPort(port, 'port'),
      checkPort(backlog, 'backlog'),
    );
  },
  makeDual(address, port = 0, backlog = 128) {
    return native.makeSocketDual(
      checkText(address, 'address'),
      checkPort(port, 'port'),
      checkPort(backlog, 'backlog'),
    );
  },
};

/* --- App extra helpers & multiport ---------------------------------------- */

class ExtraApp {
  #handle;

  constructor(handle) {
    this.#handle = handle;
    handles.set(this, handle);
  }

  static create() {
    return new ExtraApp(native.extraAppCreate());
  }

  use(mw) {
    return native.extraAppUse(this.#handle, getHandle(mw, Middleware, 'Middleware'));
  }

  setAssetPrefix(prefix) {
    return native.appAssetPrefix(this.#handle, checkText(prefix, 'prefix'));
  }

  addAsset(name, data, contentType = null) {
    return native.appAssetAdd(
      this.#handle,
      checkText(name, 'name'),
      toBuffer(data, 'data'),
      checkOptionalText(contentType, 'contentType'),
    );
  }

  addAssetFile(name, filePath, contentType = null) {
    return native.appAssetAddFile(
      this.#handle,
      checkText(name, 'name'),
      checkText(filePath, 'filePath'),
      checkOptionalText(contentType, 'contentType'),
    );
  }

  assetUrl(name) {
    return native.appAssetUrl(this.#handle, checkText(name, 'name'));
  }

  autoRdbms(port) {
    return native.appAutoRdbms(this.#handle, checkInt32(port, 'port'));
  }

  configureBdr(options = {}) {
    const { maxBytes = 0, maxEntryAgeSec = 0, revalidateHits = 0 } = options;
    if (typeof maxEntryAgeSec !== 'number' || !Number.isFinite(maxEntryAgeSec)) {
      throw new TypeError('maxEntryAgeSec must be a finite number');
    }
    native.appConfigureBdr(
      this.#handle,
      checkNonNegativeIntOrBigInt(maxBytes, 'maxBytes'),
      maxEntryAgeSec,
      checkNonNegativeIntOrBigInt(revalidateHits, 'revalidateHits'),
    );
  }

  enableMetrics() {
    native.appEnableMetrics(this.#handle);
  }

  enableOpenapi(jsonPath = null, meta = {}) {
    const { title = null, version = null, description = null, serverUrl = null } = meta;
    native.appEnableOpenapi(
      this.#handle,
      checkOptionalText(jsonPath, 'jsonPath'),
      checkOptionalText(title, 'title'),
      checkOptionalText(version, 'version'),
      checkOptionalText(description, 'description'),
      checkOptionalText(serverUrl, 'serverUrl'),
    );
  }

  enableSwagger(mountPath, openapiJsonPath) {
    native.appEnableSwagger(
      this.#handle,
      checkText(mountPath, 'mountPath'),
      checkText(openapiJsonPath, 'openapiJsonPath'),
    );
  }

  getDb() {
    return native.appGetDb(this.#handle);
  }

  getDbPool() {
    return native.appGetDbPool(this.#handle);
  }

  getRedisPool() {
    return native.appGetRedisPool(this.#handle);
  }

  getScheduler() {
    return native.appGetScheduler(this.#handle);
  }

  enableGrpcHealth() {
    return native.appGrpcHealth(this.#handle);
  }

  setGrpcHealthStatus(service, serving) {
    return native.appGrpcHealthSetStatus(
      this.#handle,
      checkText(service, 'service'),
      checkBool(serving, 'serving'),
    );
  }

  grpcHealthWatchers() {
    return native.appGrpcHealthWatchers(this.#handle);
  }

  enableGrpcReflection() {
    return native.appGrpcReflection(this.#handle);
  }

  unregisterGrpc(service, method) {
    return native.appGrpcUnregister(
      this.#handle,
      checkText(service, 'service'),
      checkText(method, 'method'),
    );
  }

  http3Context() {
    const h = native.appHttp3Context(this.#handle);
    return h ? new Http3Context(h) : null;
  }

  setMaxMemspace(size) {
    native.appSetMaxMemspace(this.#handle, checkNonNegativeIntOrBigInt(size, 'size'));
  }

  setTlsGroups(groups = null) {
    native.appSetTlsGroups(this.#handle, checkOptionalText(groups, 'groups'));
  }

  useDb(dbPath) {
    return native.appUseDb(this.#handle, checkText(dbPath, 'dbPath'));
  }

  useDbPool(dbPath, maxConns = 4) {
    return native.appUseDbPool(
      this.#handle,
      checkText(dbPath, 'dbPath'),
      checkNonNegativeIntOrBigInt(maxConns, 'maxConns'),
    );
  }

  useEch(echKeyPath, echDirPath) {
    return native.appUseEch(
      this.#handle,
      checkText(echKeyPath, 'echKeyPath'),
      checkText(echDirPath, 'echDirPath'),
    );
  }

  useHttp3(enabled) {
    return native.appUseHttp3(this.#handle, checkBool(enabled, 'enabled'));
  }

  useHttps3(enabled) {
    return native.appUseHttps3(this.#handle, checkBool(enabled, 'enabled'));
  }

  useNukeDb(dbPath, syncIntervalMs = 1000) {
    return native.appUseNukeDb(
      this.#handle,
      checkText(dbPath, 'dbPath'),
      checkInt32(syncIntervalMs, 'syncIntervalMs'),
    );
  }

  usePqcLayer(enabled) {
    native.appUsePqcLayer(this.#handle, checkBool(enabled, 'enabled'));
  }

  useRedis(host, port, maxConns = 4) {
    return native.appUseRedis(
      this.#handle,
      checkText(host, 'host'),
      checkInt32(port, 'port'),
      checkNonNegativeIntOrBigInt(maxConns, 'maxConns'),
    );
  }

  useScheduler(workerCount = 2, queueCapacity = 64) {
    return native.appUseScheduler(
      this.#handle,
      checkNonNegativeIntOrBigInt(workerCount, 'workerCount'),
      checkNonNegativeIntOrBigInt(queueCapacity, 'queueCapacity'),
    );
  }

  wsAllowOrigins(path, origins = null) {
    return native.appWsAllowOrigins(
      this.#handle,
      checkText(path, 'path'),
      origins === null || origins === undefined ? null : checkStringArray(origins, 'origins'),
    );
  }

  wsSetDeflate(path, enabled) {
    return native.appWsSetDeflate(
      this.#handle,
      checkText(path, 'path'),
      checkBool(enabled, 'enabled'),
    );
  }

  multiportGetApp(port) {
    const h = native.multiportGetApp(this.#handle, checkPort(port, 'port'));
    return h ? new ExtraApp(h) : null;
  }

  destroy() {
    native.extraAppDestroy(this.#handle);
  }
}

const appExtra = {
  ExtraApp,
  create() {
    return ExtraApp.create();
  },
};

const multiport = {
  createFromArray(ports) {
    if (!Array.isArray(ports)) throw new TypeError('ports must be an array of numbers');
    for (let i = 0; i < ports.length; i += 1) {
      checkPort(ports[i], `ports[${i}]`);
    }
    return native.createMultiportFromArray(ports);
  },
};

module.exports = {
  httpExtra,
  httpsExtra,
  http2FlowControl,
  http3Extra,
  healthzExtra,
  metricsExtra,
  mux,
  middleware,
  reactor,
  ioQueue,
  connRegistry,
  streamReq,
  sockets,
  appExtra,
  multiport,
};
