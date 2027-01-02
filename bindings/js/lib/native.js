'use strict';

const os = require('node:os');
const path = require('node:path');

/**
 * Loads the addon. The node executable exports the functions of its built-in
 * zlib and OpenSSL. On Linux with glibc, RTLD_DEEPBIND makes the addon use the
 * shared libraries it was linked with instead.
 */
function loadNative() {
  const file = path.join(__dirname, '..', 'build', 'Release', 'cwist.node');
  const { RTLD_NOW, RTLD_DEEPBIND } = os.constants.dlopen ?? {};
  if (RTLD_DEEPBIND === undefined) return require(file);
  const mod = { exports: {} };
  process.dlopen(mod, file, RTLD_NOW | RTLD_DEEPBIND);
  return mod.exports;
}

module.exports = loadNative();
