'use strict';

const native = require('./native');

const SAME_SITE = ['Strict', 'Lax', 'None'];

/** Cookies of a Cookie header, by name. The first one of a name wins. */
function parseCookies(header) {
  const out = Object.create(null);
  const pairs = header ? native.parseCookies(header) : [];
  for (let i = 0; i < pairs.length; i += 2) out[pairs[i]] = pairs[i + 1];
  return out;
}

/** Value of the Set-Cookie header for a cookie. A null `value` deletes it. */
function formatCookie(name, value, options = {}) {
  const { path = '/', domain = '', sameSite = '', maxAge, expires } = options;
  if (sameSite !== '' && !SAME_SITE.includes(sameSite)) {
    throw new TypeError(`sameSite must be one of ${SAME_SITE.join(', ')}`);
  }
  // CWIST leaves Max-Age out for 0, which would make a session cookie.
  if (maxAge !== undefined && !(Number.isInteger(maxAge) && maxAge > 0 && maxAge < 2 ** 31)) {
    throw new RangeError('maxAge must be a positive number of seconds; see clearCookie()');
  }
  if (expires !== undefined && !(expires instanceof Date && !Number.isNaN(expires.getTime()))) {
    throw new TypeError('expires must be a valid Date');
  }
  const header = native.formatCookie(String(name), value === null ? null : String(value),
    String(path), String(domain), sameSite, expires ? expires.toUTCString() : '', maxAge ?? 0,
    Boolean(options.httpOnly), Boolean(options.secure), Boolean(options.partitioned));
  if (header === null) {
    throw new TypeError(`invalid name or options for cookie ${JSON.stringify(String(name))}`);
  }
  return header;
}

module.exports = { formatCookie, parseCookies };
