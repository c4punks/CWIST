'use strict';

const os = require('node:os');
const path = require('node:path');

const native = loadNative();

/**
 * Loads the addon. The node executable exports the functions of its built-in
 * zlib and OpenSSL. On Linux with glibc, RTLD_DEEPBIND makes the addon use the
 * shared libraries it was linked with instead.
 */
function loadNative() {
  const file = path.join(__dirname, 'build', 'Release', 'cwist.node');
  const { RTLD_NOW, RTLD_DEEPBIND } = os.constants.dlopen ?? {};
  if (RTLD_DEEPBIND === undefined) return require(file);
  const mod = { exports: {} };
  process.dlopen(mod, file, RTLD_NOW | RTLD_DEEPBIND);
  return mod.exports;
}

const METHODS = ['GET', 'POST', 'PUT', 'DELETE', 'PATCH', 'HEAD', 'OPTIONS'];
const TOKEN = /^[!#$%&'*+\-.^_`|~0-9A-Za-z]+$/;
// eslint-disable-next-line no-control-regex
const BAD_VALUE = /[^\t\x20-\x7e\x80-\xff]/;
// CWIST writes these itself from the body and the connection.
const FRAMING = new Set(['content-length', 'transfer-encoding', 'connection']);
const EMPTY = Buffer.alloc(0);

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

  /** Body as UTF-8 text. */
  text() {
    return this.body.toString('utf8');
  }

  /** Body parsed as JSON. Throws SyntaxError when it is not JSON. */
  json() {
    return JSON.parse(this.text());
  }
}

/** The answer to one request. It may be sent after the handler returned. */
class Response {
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
function fail(handle, res, error) {
  console.error(error);
  if (res.sent) return;
  const body = Buffer.from('Internal Server Error');
  native.respond(handle, 500, ['Content-Type', 'text/plain; charset=utf-8'], body);
}

/** A CWIST application: routes and one HTTP server. */
class App {
  #native = native.createApp();
  #handlers = [];
  #state = 'idle'; // idle -> starting -> running -> idle
  #ready;
  #closed = Promise.resolve();

  /** Adds a route. `path` may hold `:name` segments. */
  route(method, pathname, handler) {
    const verb = String(method).toUpperCase();
    if (!METHODS.includes(verb)) throw new TypeError(`unsupported method: ${method}`);
    if (typeof pathname !== 'string' || !pathname.startsWith('/') || pathname.includes('\0')) {
      throw new TypeError(`invalid path: ${JSON.stringify(pathname)}`);
    }
    if (typeof handler !== 'function') throw new TypeError('the handler must be a function');
    native.route(this.#native, verb, pathname, this.#handlers.length);
    this.#handlers.push(handler);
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
   * Starts the server on `port` (0 picks a free one). Resolves with the port
   * once connections are accepted; rejects when the port cannot be bound.
   */
  listen(port) {
    if (!Number.isInteger(port) || port < 0 || port > 65535) {
      return Promise.reject(new RangeError(`invalid port: ${port}`));
    }
    if (this.#state !== 'idle') return Promise.reject(new Error('the app is already listening'));
    const ready = deferred();
    const closed = deferred();
    try {
      native.listen(this.#native, port, (event, ...args) => {
        if (event === 'request') {
          this.#dispatch(...args);
        } else if (event === 'listening') {
          this.#state = 'running';
          ready.resolve(args[0]);
        } else {
          this.#state = 'idle';
          ready.reject(new Error(`cannot listen on port ${port}`)); // No-op after "listening".
          closed.resolve();
        }
      });
    } catch (error) {
      return Promise.reject(error);
    }
    this.#state = 'starting';
    this.#ready = ready.promise;
    this.#closed = closed.promise;
    return ready.promise;
  }

  /**
   * Stops accepting connections, waits for open requests (up to
   * CWIST_DRAIN_TIMEOUT seconds) and resolves when the server has stopped.
   */
  async close() {
    if (this.#state === 'starting') await this.#ready.catch(() => {});
    if (this.#state === 'running') native.shutdown(this.#native);
    await this.#closed;
  }

  /** Resolves when the server has stopped, by close(), SIGTERM or SIGINT. */
  get closed() {
    return this.#closed;
  }

  #dispatch(handle, id, method, pathname, query, version, headers, params, body) {
    const res = new Response(handle);
    try {
      const req = new Request(method, pathname, query, version, headers, params, body);
      const result = this.#handlers[id](req, res);
      if (typeof result?.then === 'function') {
        result.then(undefined, (error) => fail(handle, res, error));
      }
    } catch (error) {
      fail(handle, res, error);
    }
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

module.exports = { App, Request, Response, createApp };
