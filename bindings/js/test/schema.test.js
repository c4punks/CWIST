'use strict';

const assert = require('node:assert/strict');
const { test } = require('node:test');
const { Schema, SchemaError } = require('..');

const user = new Schema({
  name: 'string',
  age: { type: 'int', aliases: ['years'] },
  score: { type: 'float', required: false },
  admin: { type: 'bool', required: false, aliases: ['is_admin'] },
  tags: { type: 'array', required: false },
  extra: { type: 'object', required: false },
});
const fields = (errors) => errors.map((error) => error.field);

test('a value that fits', () => {
  const value = { name: 'caf\u00e9', age: 7, score: 1.5, admin: false, tags: [1], extra: {}, x: 1 };
  assert.deepEqual(user.check(value), []);
  assert.deepEqual(user.parse(JSON.stringify(value)), value);
  assert.deepEqual(user.parse(Buffer.from('{"name":"a","age":1}')), { name: 'a', age: 1 });
});

test('half of a surrogate pair fits a string', () => {
  assert.deepEqual(user.check({ name: '\u{1f36a}'.slice(0, 1), age: 1 }), []);
});

test('missing fields and wrong types are listed', () => {
  assert.deepEqual(user.check({ age: 1.5, score: '1', admin: 1, tags: {}, extra: [] }), [
    { field: 'name', message: "required field 'name' is missing" },
    { field: 'age', message: "expected type 'int'" },
    { field: 'score', message: "expected type 'float'" },
    { field: 'admin', message: "expected type 'bool'" },
    { field: 'tags', message: "expected type 'array'" },
    { field: 'extra', message: "expected type 'object'" },
  ]);
  assert.deepEqual(fields(user.check([])), ['(root)']);
  assert.deepEqual(fields(user.check({ name: 'a', age: 2 ** 53 })), ['age']);
});

test('parse throws a SchemaError with the same list', () => {
  assert.throws(() => user.parse('{"name":1}'), (error) => {
    assert.ok(error instanceof SchemaError && error instanceof Error);
    assert.deepEqual(fields(error.errors), ['name', 'age']);
    assert.equal(error.message, "name: expected type 'string'; age: required field 'age' is missing");
    return true;
  });
  for (const text of ['', '{', '{"name":"a","age":1}x', '{"name":"a","age":1,"age":2}',
    '{"name":"a\\u0000","age":1}', 'null',
    '{"name":"a","age":1}\0', '{"name":"a\0","age":1}']) {
    assert.throws(() => user.parse(text), SchemaError, text);
  }
});

test('heal repairs syntax, names and types', () => {
  const { value, changed, log } = user.heal('{"Name": "a", "years": "42", "is_admin": "true",');
  assert.deepEqual(value, { name: 'a', age: 42, admin: true });
  assert.equal(changed, true);
  assert.match(log, /L1.*L2/);
  assert.deepEqual(user.check(value), []);
  assert.deepEqual(user.heal('{"name":"a","age":1}'),
    { value: { name: 'a', age: 1 }, changed: false, log: '' });
  assert.equal(user.heal('not json').value, undefined);
});

test('definitions and arguments are checked', () => {
  assert.throws(() => new Schema(), /must be an object/);
  assert.throws(() => new Schema({ a: 'number' }), /type of a/);
  assert.throws(() => new Schema({ a: null }), /type of a/);
  assert.throws(() => new Schema({ '': 'int' }), /field name/);
  assert.throws(() => new Schema({ 'a\0': 'int' }), /NUL/);
  assert.throws(() => new Schema({ a: { type: 'int', required: 1 } }), /required of a/);
  assert.throws(() => new Schema({ a: { type: 'int', aliases: Array(9).fill('b') } }), /aliases/);
  assert.throws(() => new Schema({ a: { type: 'int', aliases: [''] } }), /field name/);
  assert.throws(() => user.check(undefined), /no JSON form/);
  assert.throws(() => user.check({ name: 'a\0' }), /NUL/);
  assert.deepEqual(new Schema({}).check({ a: 1 }), []);
  const eight = new Schema({ a: { type: 'int', aliases: [...'bcdefghi'] } });
  assert.deepEqual(eight.heal('{"i":1}').value, { a: 1 });
});
