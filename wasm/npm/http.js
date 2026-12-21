/*
 * cwist-wasm HTTP framing: the serialized HTTP/1.1 request and response that
 * cross the cwist-guest dispatch boundary (wit/cwist.wit), built from and
 * parsed into the fetch-shaped objects the adapter exposes.
 */
'use strict';

const ENCODER = new TextEncoder();
const DECODER = new TextDecoder();

const HTTP_TOKEN_RE = /^[!#$%&'*+\-.^_`|~0-9A-Za-z]+$/;
const PATH_INVALID_CHAR_RE = /[\x00-\x20\x7f]/;
const HEADER_VALUE_INVALID_CHAR_RE = /[\x00-\x08\x0a-\x1f\x7f]/;
const ABSOLUTE_OR_AUTHORITY_URI_RE = /^[A-Za-z][A-Za-z0-9+\-.]*:/;

/**
 * Build a raw HTTP/1.1 request from a fetch-like init object.
 * @param {{method?: string, path?: string, headers?: Object, body?: (string|Uint8Array)}} init
 * @returns {Uint8Array}
 */
function buildRequestBytes(init) {
  const req = init || {};
  const rawMethod = req.method == null ? 'GET' : req.method;
  if (typeof rawMethod !== 'string') {
    throw new TypeError('cwist-wasm: HTTP method must be a string');
  }
  const method = rawMethod.toUpperCase();
  if (!HTTP_TOKEN_RE.test(method)) {
    throw new TypeError('cwist-wasm: invalid HTTP method: ' + JSON.stringify(rawMethod));
  }

  const path = req.path == null ? '/' : req.path;
  if (typeof path !== 'string' || path.length === 0 || PATH_INVALID_CHAR_RE.test(path) ||
      !(path[0] === '/' || path === '*' || ABSOLUTE_OR_AUTHORITY_URI_RE.test(path))) {
    throw new TypeError('cwist-wasm: invalid HTTP request path: ' + JSON.stringify(path));
  }

  const headers = req.headers == null ? {} : req.headers;
  if (typeof headers !== 'object') {
    throw new TypeError('cwist-wasm: headers must be an object');
  }
  let body = req.body;
  if (typeof body === 'string') {
    body = ENCODER.encode(body);
  } else if (body == null) {
    body = new Uint8Array(0);
  } else if (!(body instanceof Uint8Array)) {
    throw new TypeError('cwist-wasm: request body must be a string or Uint8Array');
  }

  let head = method + ' ' + path + ' HTTP/1.1\r\n';
  let headerLines = '';
  let hasHost = false;
  let hasLength = false;
  let hasConnection = false;
  for (const [k, v] of Object.entries(headers)) {
    if (!HTTP_TOKEN_RE.test(k)) {
      throw new TypeError('cwist-wasm: invalid HTTP header name: ' + JSON.stringify(k));
    }
    const value = String(v);
    if (HEADER_VALUE_INVALID_CHAR_RE.test(value)) {
      throw new TypeError('cwist-wasm: invalid HTTP header value for ' + JSON.stringify(k));
    }
    const lower = k.toLowerCase();
    if (lower === 'host') {
      if (hasHost) {
        throw new TypeError('cwist-wasm: duplicate Host header');
      }
      hasHost = true;
    } else if (lower === 'transfer-encoding') {
      throw new TypeError('cwist-wasm: Transfer-Encoding header is not supported');
    } else if (lower === 'content-length') {
      if (hasLength) {
        throw new TypeError('cwist-wasm: duplicate Content-Length header');
      }
      if (value !== String(body.length)) {
        throw new TypeError(
          'cwist-wasm: Content-Length ' + JSON.stringify(value) +
          ' does not match body length ' + body.length
        );
      }
      hasLength = true;
    } else if (lower === 'connection') {
      hasConnection = true;
    }
    headerLines += k + ': ' + value + '\r\n';
  }
  if (!hasHost) head += 'Host: wasm\r\n';
  head += headerLines;
  if (body.length > 0 && !hasLength) head += 'Content-Length: ' + body.length + '\r\n';
  if (!hasConnection) head += 'Connection: close\r\n';
  head += '\r\n';

  const headBytes = ENCODER.encode(head);
  const out = new Uint8Array(headBytes.length + body.length);
  out.set(headBytes, 0);
  out.set(body, headBytes.length);
  return out;
}

/**
 * Parse a serialized HTTP/1.1 response into parts.
 * Uses a null-prototype headers map to prevent Object.prototype collisions.
 * Duplicate non-Set-Cookie headers are comma-joined per RFC 9110 section 5.3.
 * A single Set-Cookie stays a string for compatibility; duplicate Set-Cookie
 * values are preserved as an array of strings.
 * @param {Uint8Array} bytes
 * @returns {{status: number, statusText: string, headers: Object, body: Uint8Array}}
 */
function parseResponseBytes(bytes) {
  // Header/body split: find CRLFCRLF. Responses from dispatch_memory always
  // carry the full header block before the body.
  let sep = -1;
  for (let i = 0; i + 3 < bytes.length; i++) {
    if (bytes[i] === 13 && bytes[i + 1] === 10 && bytes[i + 2] === 13 && bytes[i + 3] === 10) {
      sep = i;
      break;
    }
  }
  if (sep < 0) throw new Error('cwist-wasm: malformed response (no header terminator)');
  const headText = DECODER.decode(bytes.subarray(0, sep));
  const lines = headText.split('\r\n');
  const statusMatch = /^HTTP\/\d\.\d (\d{3}) ?(.*)$/.exec(lines[0] || '');
  if (!statusMatch) throw new Error('cwist-wasm: malformed status line: ' + JSON.stringify(lines[0]));
  const headers = Object.create(null);
  const headerKeys = Object.create(null);
  for (let i = 1; i < lines.length; i++) {
    const idx = lines[i].indexOf(':');
    if (idx <= 0) continue;
    const name = lines[i].slice(0, idx).trim();
    if (!name) continue;
    const value = lines[i].slice(idx + 1).trim();
    const lower = name.toLowerCase();
    const key = headerKeys[lower] || (headerKeys[lower] = name);
    if (Object.prototype.hasOwnProperty.call(headers, key)) {
      if (lower === 'set-cookie') {
        headers[key] = Array.isArray(headers[key])
          ? headers[key].concat(value)
          : [headers[key], value];
      } else {
        headers[key] = headers[key] + ', ' + value;
      }
    } else {
      headers[key] = value;
    }
  }
  // Copy: the caller may reuse the response buffer for the next dispatch.
  const body = bytes.slice(sep + 4);
  return {
    status: parseInt(statusMatch[1], 10),
    statusText: statusMatch[2],
    headers,
    body,
  };
}

module.exports = { buildRequestBytes, parseResponseBytes };
