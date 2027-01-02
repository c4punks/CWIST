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

function checkFixedBuffer(value, length, label) {
  const buf = toBuffer(value, label);
  if (buf.length !== length) {
    throw new RangeError(`${label} must be exactly ${length} bytes`);
  }
  return buf;
}

/** Deterministic request screening and HTML output escaping. */
const waf = {
  isSafe(input) {
    return native.wafIsSafe(toBuffer(input, 'input'));
  },
  addRule(pattern) {
    checkText(pattern, 'pattern');
    if (pattern === '') throw new TypeError('pattern must not be empty');
    return native.wafAddRule(pattern);
  },
  setAuditMode(auditOnly) {
    if (typeof auditOnly !== 'boolean') {
      throw new TypeError('auditOnly must be a boolean');
    }
    native.wafSetAuditMode(auditOnly);
  },
  sanitizeHtml(input) {
    return native.sanitizeHtml(checkText(input, 'input'));
  },
};

/** Double-submit CSRF token rotation helpers. */
const csrf = {
  rotateToken(options = {}) {
    const { secret = '', cookie = '' } = options;
    checkText(secret, 'secret');
    checkText(cookie, 'cookie');
    return native.csrfRotateToken(secret, cookie);
  },
};

/** Signed client-side session handle backed by CWIST session cookies. */
class Session {
  #handle;

  constructor(options = {}) {
    const { secret = '', name = '', maxAge = 0, cookie = '' } = options;
    checkText(secret, 'secret');
    checkText(name, 'name');
    checkText(cookie, 'cookie');
    if (!Number.isInteger(maxAge) || maxAge < 0 || maxAge > MAX_INT32) {
      throw new RangeError('maxAge must be a non-negative 32-bit integer');
    }
    this.#handle = native.sessionCreate(secret, name, maxAge, cookie);
  }

  get(key) {
    return native.sessionGet(this.#handle, checkText(key, 'key'));
  }

  set(key, value) {
    checkText(key, 'key');
    checkText(value, 'value');
    return native.sessionSet(this.#handle, key, value);
  }

  delete(key) {
    native.sessionDelete(this.#handle, checkText(key, 'key'));
  }

  invalidate() {
    native.sessionInvalidate(this.#handle);
  }

  commit() {
    return native.sessionCommit(this.#handle);
  }

  destroy() {
    native.sessionDestroy(this.#handle);
  }
}

/** Fixed-capacity request-scoped session arena. */
class SessionManager {
  #handle;

  constructor(capacity) {
    if (!Number.isInteger(capacity) || capacity <= 0 || capacity > 2 ** 32 - 1) {
      throw new RangeError('capacity must be a positive 32-bit integer');
    }
    this.#handle = native.sessionManagerCreate(capacity);
  }

  alloc(size) {
    if (!Number.isInteger(size) || size < 0 || size > 2 ** 32 - 1) {
      throw new RangeError('size must be a non-negative 32-bit integer');
    }
    return native.sessionManagerAlloc(this.#handle, size);
  }

  reset() {
    native.sessionManagerReset(this.#handle);
  }
}

const session = {
  create(options) {
    return new Session(options);
  },
  createManager(capacity) {
    return new SessionManager(capacity);
  },
  Session,
  SessionManager,
};

/** Hashing and MAC helpers (SipHash-2-4, SHA-256, HMAC-SHA256). */
const crypto = {
  generateHashSeed() {
    return native.generateHashSeed();
  },
  siphash24(data, key) {
    return native.siphash24(toBuffer(data, 'data'), checkFixedBuffer(key, 16, 'key'));
  },
  sha256(data) {
    return native.sha256(toBuffer(data, 'data'));
  },
  hmacSha256(key, data) {
    return native.hmacSha256(toBuffer(key, 'key'), toBuffer(data, 'data'));
  },
};

/** Authenticated v2 envelope context for sequenced payloads. */
class SeqAuthContext {
  #handle;

  constructor(key, sessionId, replayWindow = 1024) {
    if (!Number.isInteger(replayWindow) || replayWindow < 0 || replayWindow > 2 ** 32 - 1) {
      throw new RangeError('replayWindow must be a non-negative 32-bit integer');
    }
    this.#handle = native.seqAuthCreate(
      checkFixedBuffer(key, 32, 'key'),
      checkFixedBuffer(sessionId, 16, 'sessionId'),
      replayWindow,
    );
  }

  wrap(messageId, nonce, chunk) {
    return native.seqAuthWrap(
      this.#handle,
      checkFixedBuffer(messageId, 16, 'messageId'),
      checkFixedBuffer(nonce, 12, 'nonce'),
      toBuffer(chunk, 'chunk'),
    );
  }

  unwrap(wire) {
    return native.seqAuthUnwrap(this.#handle, toBuffer(wire, 'wire'));
  }

  markComplete(messageId) {
    native.seqAuthMarkComplete(this.#handle, checkFixedBuffer(messageId, 16, 'messageId'));
  }

  destroy() {
    native.seqAuthDestroy(this.#handle);
  }
}

const seqAuth = {
  createContext(key, sessionId, replayWindow) {
    return new SeqAuthContext(key, sessionId, replayWindow);
  },
  random(length) {
    if (!Number.isInteger(length) || length <= 0 || length > 1024 * 1024) {
      throw new RangeError('length must be between 1 and 1048576');
    }
    return native.seqAuthRandom(length);
  },
  split(data, chunkPayloadSize = 1024) {
    if (!Number.isInteger(chunkPayloadSize) || chunkPayloadSize <= 0 || chunkPayloadSize > 65535) {
      throw new RangeError('chunkPayloadSize must be between 1 and 65535');
    }
    return native.seqSplit(toBuffer(data, 'data'), chunkPayloadSize);
  },
  SeqAuthContext,
};

module.exports = { waf, csrf, session, crypto, seqAuth };
