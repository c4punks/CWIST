'use strict';

const fs = require('node:fs');
const path = require('node:path');
const { isMainThread } = require('node:worker_threads');

const appRealtime = require('./lib/app_realtime');
const { HttpClient, multipart, proxy, query } = require('./lib/client');
const { formatCookie, parseCookies } = require('./lib/cookie');
const {
  arena, bdr, compress, cookieExtra, css, flash, html, jsonExtra, jwtExtra,
  log, nukeExtra, orm, otel, queryMap, runtime, scheduler, seq, shutdownExtra,
  sstring, templateExtra, testClient, zod,
} = require('./lib/core_extra');
const { Db, DbPool, MySql, Postgres, cryptOpen, cryptSeal, migrate, nukeDb } = require('./lib/db');
const health = require('./lib/health');
const {
  Http3Client, MemoryDb, MultipartStream, MySqlPool, MySqlPooledConn,
  NatsSubClient, PgPool, PgPooledConn, RedisPubClient, RedisPubPool,
  RedisSubscriber, WebTransportClientSession, WebTransportClientStream,
  cryptOpenLegacy, dbSync, rdbms, transferSqliteToSocket,
} = require('./lib/http3');
const jwt = require('./lib/jwt');
const { JobQueue, Nats, Redis, RedisPool } = require('./lib/messaging');
const native = require('./lib/native');
const { color, config, graphql, logger, metrics, protobuf, sysInfo } = require('./lib/platform');
const {
  GRPC_CHANNEL_STATE, GRPC_LB_POLICY, GRPC_STATUS, GraphqlEventSource,
  GraphqlWsEndpoint, GrpcCall, GrpcChannel, GrpcChannelCall, GrpcClient,
  GrpcDecoder, LIVEMSG_CODEC, LIVEMSG_TRANSPORT, LiveMsg, PB_WIRE_TYPE,
  ProtoReader, ProtoWriter, SseResponse, WEBRTC_DATA_TYPE, WS_OPCODE,
  WebRtcConnection, WebRtcContext, WebSocketConnection, graphqlParseSubscription,
  graphqlPublish, graphqlServe, graphqlWsUpgrade, graphqlWsUpgradeResponse,
  grpcBuildError, grpcBuildResponse, grpcDecodeMessage, grpcDecodeNextMessage,
  grpcEncodeMessage, grpcMetadataGet, grpcMetadataGetBinary, grpcParseTimeout,
  websocketUpgradeResponse,
} = require('./lib/realtime');
const { Schema, SchemaError } = require('./lib/schema');
const { crypto, csrf, seqAuth, session, waf } = require('./lib/security');
const {
  appExtra, connRegistry, healthzExtra, http2FlowControl, http3Extra,
  httpExtra, httpsExtra, ioQueue, metricsExtra, middleware, multiport, mux,
  reactor, sockets, streamReq,
} = require('./lib/server_extra');
const template = require('./lib/template');

const METHODS = ['GET', 'POST', 'PUT', 'DELETE', 'PATCH', 'HEAD', 'OPTIONS'];
const TOKEN = /^[!#$%&'*+\-.^_`|~0-9A-Za-z]+$/;
// eslint-disable-next-line no-control-regex
const BAD_VALUE = /[^\t\x20-\x7e\x80-\xff]/;
// CWIST writes these itself from the body and the connection.
const FRAMING = new Set(['content-length', 'transfer-encoding', 'connection']);
const EMPTY = Buffer.alloc(0);
const STOP_SIGNALS = ['SIGTERM', 'SIGINT'];

function headerName(name) {
  if (typeof name !== 'string' || !TOKEN.test(name)) {
    throw new TypeError(`invalid header name: ${JSON.stringify(name)}`);
  }
  const key = name.toLowerCase();
  if (FRAMING.has(key)) throw new TypeError(`header ${name} is set by CWIST`);
  return key;
}

function headerValue(name, value) {
  const text = String(value);
  if (BAD_VALUE.test(text)) throw new TypeError(`invalid character in the value of header ${name}`);
  return text;
}

/** One HTTP request. A copy: it stays valid after the response was sent. */
class Request {
  #rawQuery;
  #query;
  #pairs;
  #headers;
  #cookies;

  constructor(method, pathname, rawQuery, version, headers, params, body) {
    this.method = method;
    this.path = pathname;
    this.httpVersion = version;
    this.body = body;
    this.params = Object.create(null);
    for (let i = 0; i < params.length; i += 2) this.params[params[i]] = params[i + 1];
    this.#rawQuery = rawQuery;
    this.#pairs = headers;
  }

  /** Query parameters, as a URLSearchParams. */
  get query() {
    return (this.#query ??= new URLSearchParams(this.#rawQuery));
  }

  /** Headers by lower-case name. Repeated ones are joined with ", " ("; " for Cookie). */
  get headers() {
    if (this.#headers) return this.#headers;
    const out = Object.create(null);
    // CWIST lists the last header first.
    for (let i = this.#pairs.length - 2; i >= 0; i -= 2) {
      const key = this.#pairs[i].toLowerCase();
      const value = this.#pairs[i + 1];
      out[key] = key in out ? out[key] + (key === 'cookie' ? '; ' : ', ') + value : value;
    }
    return (this.#headers = out);
  }

  /** Header `name` in any case, or undefined. */
  get(name) {
    return this.headers[String(name).toLowerCase()];
  }

  /** Cookies by name, percent-decoded. The first one of a name wins. */
  get cookies() {
    return (this.#cookies ??= parseCookies(this.headers.cookie));
  }

  /** Body as UTF-8 text. */
  text() {
    return this.body.toString('utf8');
  }

  /** Body parsed as JSON. Throws SyntaxError when it is not JSON. */
  json() {
    return JSON.parse(this.text());
  }
}

/** Sends a plain 500 instead of `res`, unless that was sent. */
let sendFailure;

/** The answer to one request. It may be sent after the handler returned. */
class Response {
  static {
    sendFailure = (res) => {
      if (res.#sent) return;
      res.#status = 500;
      res.#headers.clear();
      Response.prototype.send.call(res, 'Internal Server Error');
    };
  }

  #handle;
  #status = 200;
  #headers = new Map(); // lower-case name -> [name, value, name, value, ...]
  #sent = false;

  constructor(handle) {
    this.#handle = handle;
  }

  /** True once the response was sent. */
  get sent() {
    return this.#sent;
  }

  get statusCode() {
    return this.#status;
  }

  /** Sets the status code. */
  status(code) {
    if (!Number.isInteger(code) || code < 200 || code > 599) {
      throw new RangeError(`invalid status code: ${code}`);
    }
    this.#status = code;
    return this;
  }

  /** Sets a header, replacing earlier values of the same name. */
  set(name, value) {
    const key = headerName(name);
    this.#headers.set(key, [name, headerValue(name, value)]);
    return this;
  }

  /** Adds one more value for a header, such as a second Set-Cookie. */
  append(name, value) {
    const key = headerName(name);
    const pair = [name, headerValue(name, value)];
    const old = this.#headers.get(key);
    if (old) old.push(...pair);
    else this.#headers.set(key, pair);
    return this;
  }

  /** Adds a cookie. The value is percent-encoded; `path` is "/" by default. */
  cookie(name, value, options) {
    if (value === undefined || value === null) throw new TypeError('the cookie needs a value');
    return this.append('Set-Cookie', formatCookie(name, value, options));
  }

  /** Deletes a cookie. `path` and `domain` must be those it was set with. */
  clearCookie(name, { path, domain, httpOnly, secure, sameSite, partitioned } = {}) {
    const options = { path, domain, httpOnly, secure, sameSite, partitioned };
    return this.append('Set-Cookie', formatCookie(name, null, options));
  }

  /** First value of a header set on this response, or undefined. */
  get(name) {
    return this.#headers.get(String(name).toLowerCase())?.[1];
  }

  /**
   * Sends the response: a string (text/plain by default), a Buffer or
   * Uint8Array (application/octet-stream), any other value as JSON, or
   * nothing for an empty body.
   */
  send(body) {
    if (this.#sent) throw new Error('the response was already sent');
    let bytes = EMPTY;
    let type;
    if (typeof body === 'string') {
      bytes = Buffer.from(body, 'utf8');
      type = 'text/plain; charset=utf-8';
    } else if (body instanceof Uint8Array) {
      bytes = Buffer.from(body.buffer, body.byteOffset, body.byteLength);
      type = 'application/octet-stream';
    } else if (body !== undefined) {
      return this.json(body);
    }
    if (type && !this.#headers.has('content-type')) this.set('Content-Type', type);
    native.respond(this.#handle, this.#status, [...this.#headers.values()].flat(), bytes);
    this.#sent = true;
    this.#handle = undefined;
    return this;
  }

  /** Sends `value` as JSON. */
  json(value) {
    const text = JSON.stringify(value);
    if (text === undefined) throw new TypeError('the value has no JSON form');
    if (!this.#headers.has('content-type')) this.set('Content-Type', 'application/json');
    return this.send(text);
  }
}

/** Answers 500 for a handler that failed. The error goes to stderr, not to the client. */
function fail(res, error) {
  console.error(error);
  sendFailure(res);
}

/** Calls `fn` and sends what it throws, or its rejected promise, to `failed`. */
function guard(fn, failed) {
  try {
    const result = fn();
    if (typeof result?.then === 'function') result.then(undefined, failed);
  } catch (error) {
    failed(error);
  }
}

function checkPath(pathname) {
  if (typeof pathname !== 'string' || !pathname.startsWith('/') || pathname.includes('\0')) {
    throw new TypeError(`invalid path: ${JSON.stringify(pathname)}`);
  }
}

/** Absolute path of a file that can be read; throws the error of `fs` for others. */
function readable(file) {
  fs.accessSync(file, fs.constants.R_OK);
  return path.resolve(file);
}

function checkHandler(handler) {
  if (typeof handler !== 'function') throw new TypeError('the handler must be a function');
}

/** A CWIST application: routes and one HTTP server. */
class App {
  #native = native.createApp();
  #handlers = []; // { handler, status }
  #middleware = [];
  #onError;
  #protocol; // undefined, 'https' or 'http2'
  #state = 'idle'; // idle -> starting -> running -> idle
  #ready;
  #closed = Promise.resolve();

  /** Adds a route. `path` may hold `:name` segments. */
  route(method, pathname, handler) {
    const verb = String(method).toUpperCase();
    if (!METHODS.includes(verb)) throw new TypeError(`unsupported method: ${method}`);
    checkPath(pathname);
    checkHandler(handler);
    native.route(this.#native, verb, pathname, this.#handlers.length);
    this.#handlers.push({ handler, status: 200 });
    return this;
  }

  /**
   * Adds a middleware, `(req, res, next)`. All of them run in the order they
   * were added, before the handler of every route and of `onStatus`. The chain
   * stops at one that does not call `next()`. `next(error)` fails the request.
   */
  use(middleware) {
    checkHandler(middleware);
    this.#middleware.push(middleware);
    return this;
  }

  /**
   * Sets the handler, `(error, req, res)`, for what a middleware or handler
   * throws or rejects with. Without one the client gets a plain 500 and the
   * error is written to stderr. The response starts with status 500.
   */
  onError(handler) {
    checkHandler(handler);
    this.#onError = handler;
    return this;
  }

  /**
   * Sets the handler for a status CWIST answers itself: 404 for an unknown
   * path, 405 for a known path with another method. The response starts with
   * that status, and for 405 with the Allow header.
   */
  onStatus(status, handler) {
    if (status !== 404 && status !== 405) {
      throw new RangeError(`CWIST does not answer ${status} for a request; use 404 or 405`);
    }
    checkHandler(handler);
    native.onStatus(this.#native, status, this.#handlers.length);
    this.#handlers.push({ handler, status });
    return this;
  }

  /**
   * Serves the files of `directory` below `prefix`. CWIST does it without
   * calling JavaScript, so middleware does not run for them.
   */
  static(prefix, directory, { cacheControl = '' } = {}) {
    checkPath(prefix);
    if (!fs.statSync(directory).isDirectory()) throw new Error(`not a directory: ${directory}`);
    headerValue('Cache-Control', cacheControl);
    native.static(this.#native, prefix, path.resolve(directory), cacheControl);
    return this;
  }

  get(pathname, handler) {
    return this.route('GET', pathname, handler);
  }

  post(pathname, handler) {
    return this.route('POST', pathname, handler);
  }

  put(pathname, handler) {
    return this.route('PUT', pathname, handler);
  }

  delete(pathname, handler) {
    return this.route('DELETE', pathname, handler);
  }

  patch(pathname, handler) {
    return this.route('PATCH', pathname, handler);
  }

  /**
   * Adds GET /healthz and /ready, which report what `health.set` was told, and
   * GET /live, which only tells that the server answers. CWIST serves them
   * without calling JavaScript.
   */
  health() {
    native.enableHealth(this.#native);
    return this;
  }

  /**
   * Limits each client address to `requestsPerMinute`. Above that CWIST answers
   * 429 with Retry-After, without calling JavaScript.
   */
  rateLimit(requestsPerMinute) {
    if (!Number.isInteger(requestsPerMinute) || requestsPerMinute < 1 ||
        requestsPerMinute >= 2 ** 31) {
      throw new RangeError('requestsPerMinute must be a positive integer');
    }
    native.rateLimit(this.#native, requestsPerMinute);
    return this;
  }

  /**
   * Serves HTTPS instead of HTTP, with the PEM files `certificate` (the chain)
   * and `key`. `http2: true` also offers HTTP/2 to clients.
   */
  useHttps(certificate, key, { http2 = false } = {}) {
    if (typeof http2 !== 'boolean') throw new TypeError('http2 must be a boolean');
    if (this.#protocol === 'https') {
      throw new Error('HTTPS is already enabled; reloadTls() replaces the certificate');
    }
    this.#checkProtocol();
    native.useHttps(this.#native, readable(certificate), readable(key), http2);
    this.#protocol = 'https';
    return this;
  }

  /**
   * Replaces the certificate and key of `useHttps`, also while the server runs.
   * Open connections keep the old certificate. When the new files cannot be
   * used it throws, and the old ones stay.
   */
  reloadTls(certificate, key) {
    if (this.#protocol !== 'https') throw new Error('HTTPS is not enabled');
    native.reloadTls(this.#native, readable(certificate), readable(key));
    return this;
  }

  /** Also accepts HTTP/2 without TLS (h2c). For HTTPS, see `useHttps`. */
  useHttp2() {
    if (this.#protocol === 'http2') return this;
    this.#checkProtocol();
    native.useHttp2(this.#native);
    this.#protocol = 'http2';
    return this;
  }

  /** Registers a synchronous server-side WebSocket route. */
  ws(pathname, handler, opts = 0) {
    checkPath(pathname);
    appRealtime.addWsRoute(this.#native, pathname, handler, opts);
    return this;
  }

  /** Registers a non-blocking reactor WebSocket route. */
  wsAsync(pathname, handlers) {
    checkPath(pathname);
    appRealtime.addWsAsyncRoute(this.#native, pathname, handlers);
    return this;
  }

  /** Registers a live Server-Sent Events streaming route. */
  sse(pathname, handler) {
    checkPath(pathname);
    appRealtime.addSseRoute(this.#native, pathname, handler);
    return this;
  }

  /** Mounts a GraphQL subscription WebSocket endpoint on `pathname`. */
  graphqlWs(pathname, endpoint) {
    checkPath(pathname);
    appRealtime.mountGraphqlWs(this.#native, pathname, endpoint);
    return this;
  }

  /** Registers a gRPC unary handler. */
  grpcUnary(service, method, handler) {
    return appRealtime.addGrpcUnary(this.#native, service, method, handler);
  }

  /** Registers a gRPC streaming handler. */
  grpcStream(service, method, handler) {
    return appRealtime.addGrpcStream(this.#native, service, method, handler);
  }

  /** Registers the process-wide WebTransport session handler. */
  useWebTransport(handler) {
    appRealtime.useWebTransport(this.#native, handler);
    return this;
  }

  /** Sets the native CWIST error handler. */
  setNativeErrorHandler(handler) {
    appRealtime.setErrorHandler(this.#native, handler);
    return this;
  }

  /** Mounts an auto-managed RDBMS runtime on this app. */
  mountRdbms(provider, port) {
    return appRealtime.rdbmsMountRuntime(this.#native, provider, port);
  }

  /** Dispatches a raw HTTP request buffer through this app in memory. */
  dispatchMemory(rawRequest) {
    return appRealtime.dispatchMemory(this.#native, rawRequest);
  }

  #checkProtocol() {
    if (this.#protocol) throw new Error('useHttps() and useHttp2() exclude each other');
  }

  /**
   * Starts the server on `port` (0 picks a free one). Resolves with the port
   * once connections are accepted; rejects when the port cannot be bound.
   *
   * `drainTimeout` is how many seconds a stop waits for open requests.
   * SIGTERM and SIGINT stop the server like `close()`, unless `signals` is
   * false or the server runs in a worker thread.
   */
  listen(port, { drainTimeout, signals = true } = {}) {
    if (!Number.isInteger(port) || port < 0 || port > 65535) {
      return Promise.reject(new RangeError(`invalid port: ${port}`));
    }
    if (typeof signals !== 'boolean') {
      return Promise.reject(new TypeError('signals must be a boolean'));
    }
    if (drainTimeout !== undefined &&
        !(Number.isInteger(drainTimeout) && drainTimeout >= 0 && drainTimeout <= 3600)) {
      return Promise.reject(new RangeError(`invalid drainTimeout: ${drainTimeout}`));
    }
    if (this.#state !== 'idle') return Promise.reject(new Error('the app is already listening'));
    const ready = deferred();
    const closed = deferred();
    // The addon stops the server on a signal and passes it on to Node. Node
    // installs its handler with the first listener, which would replace that of
    // the addon, so add one before. In a worker, signals belong to the main thread.
    const handle = signals && isMainThread;
    const stop = () => void this.close();
    const forget = () => STOP_SIGNALS.forEach((name) => process.removeListener(name, stop));
    if (handle) STOP_SIGNALS.forEach((name) => process.on(name, stop));
    try {
      native.listen(this.#native, port, handle, drainTimeout ?? -1, (event, ...args) => {
        if (event === 'request') {
          this.#dispatch(...args);
        } else if (event === 'listening') {
          this.#state = 'running';
          ready.resolve(args[0]);
        } else {
          this.#state = 'idle';
          forget();
          ready.reject(new Error(`cannot listen on port ${port}`)); // No-op after "listening".
          closed.resolve();
        }
      });
    } catch (error) {
      forget();
      return Promise.reject(error);
    }
    this.#state = 'starting';
    this.#ready = ready.promise;
    this.#closed = closed.promise;
    return ready.promise;
  }

  /**
   * Stops accepting connections, waits for open requests (up to the
   * `drainTimeout` of `listen`) and resolves when the server has stopped.
   */
  async close() {
    if (this.#state === 'starting') await this.#ready.catch(() => {});
    if (this.#state === 'running') native.shutdown(this.#native);
    await this.#closed;
  }

  /** Resolves when the server has stopped, by close() or a signal. */
  get closed() {
    return this.#closed;
  }

  #dispatch(handle, id, method, pathname, query, version, headers, params, body, allow) {
    const { handler, status } = this.#handlers[id];
    const req = new Request(method, pathname, query, version, headers, params, body);
    const res = new Response(handle).status(status);
    if (allow) res.set('Allow', allow);
    const failed = (error) => {
      if (!this.#onError || res.sent) return fail(res, error);
      res.status(500);
      guard(() => this.#onError(error, req, res), (again) => fail(res, again));
    };
    const step = (index) => {
      const middleware = this.#middleware[index];
      if (!middleware) return guard(() => handler(req, res), failed);
      let called = false;
      const next = (error) => {
        // Not thrown: next() may run in a callback, where nothing catches it.
        if (called) return failed(new Error('next() was called twice'));
        called = true;
        if (error !== undefined) failed(error);
        else step(index + 1);
      };
      guard(() => middleware(req, res, next), failed);
    };
    step(0);
  }
}

function deferred() {
  const out = {};
  out.promise = new Promise((resolve, reject) => Object.assign(out, { resolve, reject }));
  return out;
}

/** Creates an App. */
function createApp() {
  return new App();
}

module.exports = {
  App, Db, DbPool, GRPC_CHANNEL_STATE, GRPC_LB_POLICY, GRPC_STATUS,
  GraphqlEventSource, GraphqlWsEndpoint, GrpcCall, GrpcChannel, GrpcChannelCall,
  GrpcClient, GrpcDecoder, Http3Client, HttpClient, JobQueue, LIVEMSG_CODEC,
  LIVEMSG_TRANSPORT, LiveMsg, MemoryDb, MultipartStream, MySql, MySqlPool,
  MySqlPooledConn, Nats, NatsSubClient, PB_WIRE_TYPE, PgPool, PgPooledConn,
  Postgres, ProtoReader, ProtoWriter, Redis, RedisPool, RedisPubClient,
  RedisPubPool, RedisSubscriber, Request, Response, Schema, SchemaError,
  SseResponse, WEBRTC_DATA_TYPE, WS_OPCODE, WebRtcConnection, WebRtcContext,
  WebSocketConnection, WebTransportClientSession, WebTransportClientStream,
  appExtra, appRealtime, arena, bdr, color, compress, config, connRegistry, cookieExtra,
  createApp, cryptOpen, cryptOpenLegacy, cryptSeal, crypto, csrf, css, dbSync,
  flash, graphql, graphqlParseSubscription, graphqlPublish, graphqlServe,
  graphqlWsUpgrade, graphqlWsUpgradeResponse, grpcBuildError, grpcBuildResponse,
  grpcDecodeMessage, grpcDecodeNextMessage, grpcEncodeMessage, grpcMetadataGet,
  grpcMetadataGetBinary, grpcParseTimeout, health, healthzExtra, html,
  http2FlowControl, http3Extra, httpExtra, httpsExtra, ioQueue, jsonExtra, jwt,
  jwtExtra, log, logger, metrics, metricsExtra, middleware, migrate, multipart,
  multiport, mux, nukeDb, nukeExtra, orm, otel, protobuf, proxy, query,
  queryMap, rdbms, reactor, runtime, scheduler, seq, seqAuth, session,
  shutdownExtra, sockets, sstring, streamReq, sysInfo, template, templateExtra,
  testClient, transferSqliteToSocket, waf, websocketUpgradeResponse, zod,
};
