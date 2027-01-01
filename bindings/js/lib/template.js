'use strict';

const { toJson } = require('./json');
const native = require('./native');

function run(isFile, source, data = {}, { includeRoot } = {}) {
  if (typeof source !== 'string') {
    throw new TypeError(`the template${isFile ? ' path' : ''} must be a string`);
  }
  if (data === null || typeof data !== 'object' || Array.isArray(data)) {
    throw new TypeError('the template data must be an object');
  }
  if (includeRoot !== undefined && (typeof includeRoot !== 'string' || includeRoot === '')) {
    throw new TypeError('includeRoot must be the path of a directory');
  }
  return native.renderTemplate(isFile, source, toJson('the template data', data),
    includeRoot ?? '');
}

/** Renders the template `source` with the members of `data`. */
function render(source, data, options) {
  return run(false, source, data, options);
}

/** Renders the template in `file`. Reads it, and its includes, each time. */
function renderFile(file, data, options) {
  return run(true, file, data, options);
}

module.exports = { render, renderFile };
