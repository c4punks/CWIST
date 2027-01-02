'use strict';

const { toJson } = require('./json');
const native = require('./native');

const TYPES = ['string', 'int', 'float', 'bool', 'object', 'array']; // cwist_field_type_t
const MAX_ALIASES = 8; // CWIST_SCHEMA_MAX_ALIASES

function fieldName(name) {
  if (typeof name !== 'string' || name === '') {
    throw new TypeError('a field name must be a string that is not empty');
  }
  return name;
}

/** One field as [type, required, name, alias, ...]. */
function field(name, definition) {
  const { type, required = true, aliases = [] } =
    typeof definition === 'string' ? { type: definition } : definition ?? {};
  const index = TYPES.indexOf(type);
  if (index < 0) throw new TypeError(`the type of ${name} must be one of ${TYPES.join(', ')}`);
  if (typeof required !== 'boolean') throw new TypeError(`required of ${name} must be a boolean`);
  if (!Array.isArray(aliases) || aliases.length > MAX_ALIASES) {
    throw new TypeError(`aliases of ${name} must be an array of at most ${MAX_ALIASES} names`);
  }
  return [index, required, fieldName(name), ...aliases.map(fieldName)];
}

/** Thrown by `Schema.parse`. `errors` lists what is wrong. */
class SchemaError extends Error {
  constructor(errors) {
    super(errors.map(({ field: name, message }) => `${name}: ${message}`).join('; '));
    this.name = 'SchemaError';
    this.errors = errors;
  }
}

/** The fields a JSON object must have, and their types. */
class Schema {
  #native;

  constructor(fields) {
    if (fields === null || typeof fields !== 'object' || Array.isArray(fields)) {
      throw new TypeError('the fields must be an object');
    }
    const list = Object.entries(fields).map(([name, definition]) => field(name, definition));
    this.#native = native.createSchema(list);
  }

  #errors(json) {
    const flat = native.checkSchema(this.#native, json);
    const errors = [];
    for (let i = 0; i < flat.length; i += 2) errors.push({ field: flat[i], message: flat[i + 1] });
    return errors;
  }

  /** What is wrong with `value`, as a list of `{ field, message }`; empty when it fits. */
  check(value) {
    return this.#errors(toJson('the value', value));
  }

  /** Parses JSON text and checks it. Throws a SchemaError when it does not fit. */
  parse(text) {
    const json = String(text);
    // A NUL character is not valid JSON, and CWIST strings end at one.
    const errors = json.includes('\0')
      ? [{ field: '(root)', message: 'JSON parse error: invalid syntax' }]
      : this.#errors(json);
    if (errors.length > 0) throw new SchemaError(errors);
    return JSON.parse(json);
  }

  /**
   * Repairs JSON text: syntax such as a trailing comma or a missing bracket,
   * names that are an alias or spelled differently, and values of another type
   * such as "42". Returns `{ value, changed, log }`, without checking that the
   * value fits; `value` is undefined when the text cannot be repaired.
   */
  heal(text) {
    const [json, changed, log] = native.healJson(this.#native, String(text));
    return { value: json === null ? undefined : JSON.parse(json), changed, log };
  }
}

module.exports = { Schema, SchemaError };
