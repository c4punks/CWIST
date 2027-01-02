'use strict';

// A \u0000 escape, which is one with an even number of backslashes before it.
const NUL_ESCAPE = /(?<!\\)(?:\\\\)*\\u0000/;

// JSON.stringify escapes half of a surrogate pair, which CWIST refuses to parse.
const LONE_SURROGATE = /(?<!\\)((?:\\\\)*)\\ud[89a-f][0-9a-f]{2}/g;

/**
 * JSON text of `value` for CWIST, whose strings end at a NUL character. Half of
 * a surrogate pair, as `slice` leaves it of an emoji, becomes U+FFFD.
 */
function toJson(what, value) {
  const text = JSON.stringify(value);
  if (text === undefined) throw new TypeError(`${what} has no JSON form`);
  if (NUL_ESCAPE.test(text)) throw new TypeError(`${what} must not contain a NUL character`);
  return text.replace(LONE_SURROGATE, '$1\ufffd');
}

module.exports = { toJson };
