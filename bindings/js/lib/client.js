'use strict';

const native = require('./native');

const MAX_INT32 = 2 ** 31 - 1;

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

function checkPort(port, label) {
  if (!Number.isInteger(port) || port < 0 || port > 65535) {
    throw new RangeError(`${label} must be an integer between 0 and 65535`);
  }
  return port;
}

function flattenHeaders(headers) {
  if (!headers) return [];
  const pairs = [];
  if (Array.isArray(headers)) {
    for (const entry of headers) {
      if (!Array.isArray(entry) || entry.length !== 2) {
        throw new TypeError('header entries must be [name, value] pairs');
      }
      pairs.push(checkText(String(entry[0]), 'header name'),
        checkText(String(entry[1]), 'header value'));
    }
    return pairs;
  }
  if (typeof headers !== 'object') {
    throw new TypeError('headers must be an object or array of [name, value] pairs');
  }
  for (const [key, value] of Object.entries(headers)) {
    if (value === undefined || value === null) continue;
    pairs.push(checkText(key, 'header name'), checkText(String(value), 'header value'));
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

/** Synchronous HTTP/1.1 + HTTP/2 client backed by libcurl. */
class HttpClient {
  #handle;

  constructor() {
    this.#handle = native.httpClientCreate();
  }

  setTimeout(timeoutMs) {
    if (!Number.isInteger(timeoutMs) || timeoutMs < 0 || timeoutMs > MAX_INT32) {
      throw new RangeError('timeoutMs must be a non-negative 32-bit integer');
    }
    native.httpClientSetTimeout(this.#handle, timeoutMs);
    return this;
  }

  setConnectTimeout(timeoutMs) {
    if (!Number.isInteger(timeoutMs) || timeoutMs < 0) {
      throw new RangeError('timeoutMs must be a non-negative integer');
    }
    native.httpClientSetConnectTimeout(this.#handle, timeoutMs);
    return this;
  }

  setFollowRedirects(follow) {
    native.httpClientSetFollowRedirects(this.#handle, Boolean(follow));
    return this;
  }

  enableAltsvc(enabled) {
    native.httpClientEnableAltsvc(this.#handle, Boolean(enabled));
    return this;
  }

  setAltsvcDb(filePath) {
    native.httpClientSetAltsvcDb(this.#handle, filePath ? checkText(filePath, 'path') : '');
    return this;
  }

  setPoolSize(maxConns) {
    if (!Number.isInteger(maxConns) || maxConns < 1 || maxConns > 256) {
      throw new RangeError('maxConns must be between 1 and 256');
    }
    return native.httpClientSetPoolSize(this.#handle, maxConns);
  }

  getPoolSize() {
    return native.httpClientGetPoolSize(this.#handle);
  }

  setProxy(proxyUrl) {
    return native.httpClientSetProxy(this.#handle, proxyUrl ? checkText(proxyUrl, 'proxyUrl') : '');
  }

  setCaBundle(filePath) {
    native.httpClientSetCaBundle(this.#handle, filePath ? checkText(filePath, 'path') : '');
    return this;
  }

  setClientCert(certPath, keyPath) {
    native.httpClientSetClientCert(
      this.#handle,
      certPath ? checkText(certPath, 'certPath') : '',
      keyPath ? checkText(keyPath, 'keyPath') : '',
    );
    return this;
  }

  setFileRoot(rootDir) {
    return native.httpClientSetFileRoot(this.#handle, rootDir ? checkText(rootDir, 'rootDir') : '');
  }

  request(method, url, options = {}) {
    checkText(url, 'url');
    const verb = checkText(String(method).toUpperCase(), 'method');
    const headerPairs = flattenHeaders(options.headers);
    const body = options.body === undefined || options.body === null
      ? null
      : toBuffer(options.body, 'body');
    const res = native.httpClientRequest(this.#handle, url, verb, headerPairs, body);
    return {
      status: res.status,
      headers: pairsToObject(res.headers),
      rawHeaders: res.headers,
      body: res.body,
    };
  }

  get(url, options) {
    return this.request('GET', url, options);
  }

  post(url, body, options = {}) {
    return this.request('POST', url, { ...options, body });
  }

  close() {
    native.httpClientDestroy(this.#handle);
  }
}

/** RFC 7578 multipart/form-data parser helpers. */
const multipart = {
  extractBoundary(contentType) {
    return native.multipartExtractBoundary(checkText(contentType, 'contentType'));
  },
  parse(body, boundary) {
    checkText(boundary, 'boundary');
    if (boundary === '') throw new TypeError('boundary must not be empty');
    return native.multipartParse(toBuffer(body, 'body'), boundary);
  },
};

/** URL query string parser helper. */
const query = {
  parse(rawQuery) {
    const out = Object.create(null);
    if (!rawQuery) return out;
    const pairs = native.queryParse(checkText(rawQuery, 'rawQuery'));
    for (let i = 0; i < pairs.length; i += 2) {
      out[pairs[i]] = pairs[i + 1];
    }
    return out;
  },
};

/** Process-wide reverse proxy rule registration. */
const proxy = {
  route(origin, originRoute, target, targetRoute) {
    return native.proxyRoute(
      checkText(origin, 'origin'),
      checkText(originRoute, 'originRoute'),
      checkText(target, 'target'),
      checkText(targetRoute, 'targetRoute'),
    );
  },
  routeAddUpstream(origin, originRoute, target, targetRoute, weight = 1) {
    if (!Number.isInteger(weight) || weight < 0 || weight > 10000) {
      throw new RangeError('weight must be an integer between 0 and 10000');
    }
    return native.proxyRouteAddUpstream(
      checkText(origin, 'origin'),
      checkText(originRoute, 'originRoute'),
      checkText(target, 'target'),
      checkText(targetRoute, 'targetRoute'),
      weight,
    );
  },
  portForward(originPort, targetPort) {
    return native.proxyPortForward(
      checkPort(originPort, 'originPort'),
      checkPort(targetPort, 'targetPort'),
    );
  },
  tcpForward(originPort, targetHost, targetPort) {
    return native.proxyTcpForward(
      checkPort(originPort, 'originPort'),
      checkText(targetHost, 'targetHost'),
      checkPort(targetPort, 'targetPort'),
    );
  },
  udpForward(originPort, targetHost, targetPort) {
    return native.proxyUdpForward(
      checkPort(originPort, 'originPort'),
      checkText(targetHost, 'targetHost'),
      checkPort(targetPort, 'targetPort'),
    );
  },
  reset() {
    native.proxyReset();
  },
};

module.exports = { HttpClient, multipart, query, proxy };
