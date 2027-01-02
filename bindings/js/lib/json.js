'use strict';

// A \u0000 escape, which is one with an even number of backslashes before it.
const NUL_ESCAPE = /(?<!\\)(?:\\\\)*\\u0000/;

/** JSON text of `value` for CWIST, whose strings end at a NUL character. */
function toJson(what, value) {
  const text = JSON.stringify(value);
  if (text === undefined) throw new TypeError(`${what} has no JSON form`);
  if (NUL_ESCAPE.test(text)) throw new TypeError(`${what} must not contain a NUL character`);
  return text;
}

module.exports = { toJson };
