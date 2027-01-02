'use strict';

const native = require('./native');

const MAX_INT32 = 2 ** 31 - 1;

function checkText(value, label) {
  if (typeof value !== 'string') throw new TypeError(`${label} must be a string`);
  if (value.includes('\0')) throw new TypeError(`${label} must not contain a NUL character`);
  return value;
}

/** Matches cwist_metric_id_t in include/cwist/sys/metrics/metrics.h. */
const METRIC_IDS = Object.freeze({
  URING_SQES_PENDING: 0,
  URING_BUFFERS_ACTIVE: 1,
  STREAMS_HTTP2: 2,
  STREAMS_HTTP3: 3,
  FLOW_WINDOW_HEALTH: 4,
  VALIDATION_ERRORS: 5,
  REQUESTS_TOTAL: 6,
  REQUEST_DURATION_NS: 7,
  HTTP_HEADER_OVERFLOW: 8,
  H2_HEADERS_DROPPED: 9,
  HTTP_CONTINUATION_SHED: 10,
  TLS_HANDSHAKES_TOTAL: 11,
  TLS_HANDSHAKES_RESUMED: 12,
  TLS_CONNECTIONS_ACTIVE: 13,
  TLS_HANDSHAKES_TLS12: 14,
  TLS_HANDSHAKES_TLS13: 15,
  TLS_CIPHERS_AES128_GCM: 16,
  TLS_CIPHERS_AES256_GCM: 17,
  TLS_CIPHERS_CHACHA20: 18,
  TLS_CIPHERS_OTHER: 19,
  HTTP_IDLE_REAPED: 20,
});

const LOG_LEVELS = Object.freeze({
  debug: 0,
  info: 1,
  warn: 2,
  error: 3,
});

function resolveLogLevel(level) {
  if (typeof level === 'number') {
    if (!Number.isInteger(level) || level < 0 || level > 3) {
      throw new RangeError('log level must be between 0 and 3');
    }
    return level;
  }
  const idx = LOG_LEVELS[level];
  if (idx === undefined) {
    throw new TypeError('log level must be one of debug, info, warn, error');
  }
  return idx;
}

function checkByte(value, label) {
  if (!Number.isInteger(value) || value < 0 || value > 255) {
    throw new RangeError(`${label} must be an integer between 0 and 255`);
  }
  return value;
}

/** Global lock-free Prometheus metrics registry. */
const metrics = {
  IDS: METRIC_IDS,
  renderPrometheus() {
    return native.metricsRenderPrometheus();
  },
  reset() {
    native.metricsReset();
  },
  inc(id) {
    native.metricInc(id);
  },
  add(id, delta) {
    if (!Number.isInteger(delta) || delta < 0) {
      throw new RangeError('delta must be a non-negative integer');
    }
    native.metricAdd(id, delta);
  },
  set(id, value) {
    if (typeof value !== 'number') throw new TypeError('value must be a number');
    native.metricSet(id, value);
  },
  observe(id, value) {
    if (typeof value !== 'number') throw new TypeError('value must be a number');
    native.metricObserve(id, value);
  },
  load(id) {
    return native.metricLoad(id);
  },
};

/** Application configuration (.env files and environment variables). */
class Config {
  #handle;

  constructor() {
    this.#handle = native.configCreate();
  }

  loadEnv(prefix = '') {
    native.configLoadEnv(this.#handle, checkText(prefix, 'prefix'));
    return this;
  }

  loadFile(filePath) {
    native.configLoadFile(this.#handle, checkText(filePath, 'path'));
    return this;
  }

  get(key) {
    return native.configGet(this.#handle, checkText(key, 'key'));
  }

  getInt(key, defaultValue = 0) {
    if (!Number.isInteger(defaultValue) || defaultValue < -(2 ** 31) || defaultValue > MAX_INT32) {
      throw new RangeError('defaultValue must be a 32-bit integer');
    }
    return native.configGetInt(this.#handle, checkText(key, 'key'), defaultValue);
  }

  getBool(key, defaultValue = false) {
    return native.configGetBool(this.#handle, checkText(key, 'key'), Boolean(defaultValue));
  }

  set(key, value) {
    native.configSet(this.#handle, checkText(key, 'key'), checkText(String(value), 'value'));
    return this;
  }

  destroy() {
    native.configDestroy(this.#handle);
  }
}

const config = {
  create() {
    return new Config();
  },
  Config,
};

/** Structured application logger and async background writer. */
class Logger {
  #handle;

  constructor(name) {
    this.#handle = native.loggerCreate(checkText(name, 'name'));
  }

  setLevel(level) {
    native.loggerSetLevel(this.#handle, resolveLogLevel(level));
    return this;
  }

  setColors(enabled) {
    native.loggerSetColors(this.#handle, Boolean(enabled));
    return this;
  }

  write(level, message) {
    native.loggerWrite(this.#handle, resolveLogLevel(level), checkText(String(message), 'message'));
  }

  debug(message) {
    this.write(LOG_LEVELS.debug, message);
  }

  info(message) {
    this.write(LOG_LEVELS.info, message);
  }

  warn(message) {
    this.write(LOG_LEVELS.warn, message);
  }

  error(message) {
    this.write(LOG_LEVELS.error, message);
  }

  destroy() {
    native.loggerDestroy(this.#handle);
  }
}

const logger = {
  LEVELS: LOG_LEVELS,
  create(name) {
    return new Logger(name);
  },
  asyncStart(bufferBytes = 0) {
    if (!Number.isInteger(bufferBytes) || bufferBytes < 0 || bufferBytes > 2 ** 32 - 1) {
      throw new RangeError('bufferBytes must be a non-negative 32-bit integer');
    }
    return native.loggerAsyncStart(bufferBytes);
  },
  asyncFlush() {
    native.loggerAsyncFlush();
  },
  asyncStop() {
    native.loggerAsyncStop();
  },
  asyncActive() {
    return native.loggerAsyncActive();
  },
  Logger,
};

/** System resource and monotonic clock helpers. */
const sysInfo = {
  getAvailableRam() {
    return native.getAvailableRam();
  },
  isRamCritical(thresholdBytes) {
    if (typeof thresholdBytes !== 'number' || Number.isNaN(thresholdBytes) || thresholdBytes < 0) {
      throw new RangeError('thresholdBytes must be a non-negative number');
    }
    return native.isRamCritical(thresholdBytes);
  },
  fastMonotonicSec() {
    return native.fastMonotonicSec();
  },
};

/** Color conversion and CSS minification helpers. */
const color = {
  hexToRgb(hex) {
    return native.colorHexToRgb(checkText(hex, 'hex'));
  },
  rgbToHex(r, g, b) {
    return native.colorRgbToHex(checkByte(r, 'r'), checkByte(g, 'g'), checkByte(b, 'b'));
  },
  rgbToHsl(r, g, b) {
    return native.colorRgbToHsl(checkByte(r, 'r'), checkByte(g, 'g'), checkByte(b, 'b'));
  },
  hslToRgb(h, s, l) {
    if (typeof h !== 'number' || typeof s !== 'number' || typeof l !== 'number') {
      throw new TypeError('h, s, and l must be numbers');
    }
    return native.colorHslToRgb(h, s, l);
  },
  minifyCss(css) {
    return native.cssMinify(checkText(css, 'css'));
  },
};

/** GraphQL schema and execution engine (with static JSON resolvers). */
class GraphQLSchema {
  #handle;

  constructor() {
    this.#handle = native.graphqlSchemaCreate();
  }

  addQuery(field, value) {
    checkText(field, 'field');
    return native.graphqlAddQuery(this.#handle, field, JSON.stringify(value));
  }

  addMutation(field, value) {
    checkText(field, 'field');
    return native.graphqlAddMutation(this.#handle, field, JSON.stringify(value));
  }

  execute(request) {
    const json = typeof request === 'string' ? request : JSON.stringify(request);
    checkText(json, 'request');
    return native.graphqlExecute(this.#handle, json);
  }

  destroy() {
    native.graphqlSchemaDestroy(this.#handle);
  }
}

const graphql = {
  createSchema() {
    return new GraphQLSchema();
  },
  execute(request, options = {}) {
    const schema = new GraphQLSchema();
    try {
      for (const [k, v] of Object.entries(options.queries ?? {})) schema.addQuery(k, v);
      for (const [k, v] of Object.entries(options.mutations ?? {})) schema.addMutation(k, v);
      return schema.execute(request);
    } finally {
      schema.destroy();
    }
  },
  GraphQLSchema,
};

/** Protobuf zigzag encoding helpers. */
const protobuf = {
  zigzagEncode(value) {
    return native.pbZigzagEncode(BigInt(value));
  },
  zigzagDecode(value) {
    return native.pbZigzagDecode(BigInt(value));
  },
};

module.exports = { metrics, config, logger, sysInfo, color, graphql, protobuf };
