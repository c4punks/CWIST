'use strict';

const native = require('./native');

const STATUSES = ['ok', 'degraded', 'fail']; // cwist_health_status_t

function checkName(name) {
  if (typeof name !== 'string' || name === '') {
    throw new TypeError('the name of a health check must be a string that is not empty');
  }
}

/** Sets the status of `name` in the health report of the process. */
function set(name, status) {
  checkName(name);
  const index = STATUSES.indexOf(status);
  if (index < 0) throw new TypeError(`the status must be one of ${STATUSES.join(', ')}`);
  if (!native.setHealth(name, index)) throw new Error('CWIST allows 16 health checks');
}

/** Removes `name` from the health report. Returns whether it was there. */
function remove(name) {
  checkName(name);
  return native.deleteHealth(name);
}

module.exports = { set, delete: remove };
