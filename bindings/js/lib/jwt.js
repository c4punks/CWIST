'use strict';

const native = require('./native');

const ALGORITHMS = ['HS256', 'ES256', 'RS256', 'EdDSA']; // The order of src/jwt.c.
const NO_EXPIRY = -1; // CWIST_JWT_NO_EXPIRY
const MAX_SECONDS = 2 ** 31 - 1;

function algorithmIndex(name) {
  const index = ALGORITHMS.indexOf(name);
  if (index < 0) throw new TypeError(`algorithm must be one of ${ALGORITHMS.join(', ')}`);
  return index;
}

function nonEmpty(what, value) {
  if (typeof value !== 'string' || value === '') {
    throw new TypeError(`${what} must be a string that is not empty`);
  }
  return value;
}

function optional(what, value) {
  return value === undefined ? '' : nonEmpty(what, value);
}

/**
 * Signs `payload`, an object. `key` is the secret for HS256 and a PEM private
 * key for the others.
 */
function sign(payload, key, { algorithm = 'HS256', expiresIn, keyId } = {}) {
  const index = algorithmIndex(algorithm);
  nonEmpty('key', key);
  if (payload === null || typeof payload !== 'object' || Array.isArray(payload)) {
    throw new TypeError('the payload must be an object');
  }
  if (keyId !== undefined && algorithm !== 'ES256' && algorithm !== 'EdDSA') {
    throw new TypeError(`keyId is not supported for ${algorithm}`);
  }
  // CWIST would sign these, but then every verify of the token fails.
  for (const claim of ['exp', 'nbf']) {
    if (payload[claim] !== undefined && !Number.isFinite(payload[claim])) {
      throw new TypeError(`${claim} in the payload must be a number of seconds`);
    }
  }
  // CWIST would keep exp and ignore expiresIn.
  if (expiresIn !== undefined && payload.exp !== undefined) {
    throw new TypeError('set either expiresIn or exp in the payload, not both');
  }
  let seconds = 0;
  if (expiresIn === null) {
    seconds = NO_EXPIRY;
  } else if (expiresIn !== undefined) {
    if (!Number.isInteger(expiresIn) || expiresIn < 1 || expiresIn > MAX_SECONDS) {
      throw new RangeError('expiresIn must be a positive number of seconds, or null');
    }
    seconds = expiresIn;
  } else if (payload.exp === undefined) {
    throw new TypeError('set expiresIn, or exp in the payload; expiresIn: null never expires');
  }
  const token = native.signJwt(index, JSON.stringify(payload), key, optional('keyId', keyId),
    seconds);
  if (token === null) throw new Error(`cannot sign the token: check the payload and the key`);
  return token;
}

/**
 * Checks the signature, `exp` and `nbf` of `token`, and the claims named in the
 * options. Returns the payload, or null when a check fails.
 */
function verify(token, key, options = {}) {
  const { algorithm = 'HS256', leeway = 0, issuer, audience, subject } = options;
  const index = algorithmIndex(algorithm);
  nonEmpty('key', key);
  if (!Number.isInteger(leeway) || leeway < 0 || leeway > MAX_SECONDS) {
    throw new RangeError('leeway must be a number of seconds');
  }
  if (leeway > 0 && algorithm === 'RS256') throw new TypeError('RS256 does not support leeway');
  const checks = [optional('issuer', issuer), optional('audience', audience),
    optional('subject', subject)];
  // The token comes from a client, so anything that is not one is just invalid.
  if (typeof token !== 'string' || token.includes('\0')) return null;
  const json = native.verifyJwt(index, token, key, leeway, ...checks);
  return json === null ? null : JSON.parse(json);
}

module.exports = { sign, verify };
