'use strict';

const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { after, before, test } = require('node:test');
const { template } = require('..');

const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'cwist-js-tpl-'));
const root = path.join(dir, 'views');
const file = (name) => path.join(root, name);

before(() => {
  fs.mkdirSync(root);
  fs.writeFileSync(path.join(dir, 'outside.html'), 'outside');
  fs.writeFileSync(file('item.html'), '<li>{{ item.name }}</li>');
  fs.writeFileSync(file('list.html'), '{% for item in items %}{% include "item.html" %}{% endfor %}');
  fs.writeFileSync(file('base.html'), '<b>{% block body %}base{% endblock %}</b>');
  fs.writeFileSync(file('page.html'), '{% extends "base.html" %}{% block body %}page{% endblock %}');
  fs.writeFileSync(file('escape.html'), '{% include "../outside.html" %}');
  fs.writeFileSync(file('broken.html'), 'ok {{ name');
});
after(() => fs.rmSync(dir, { recursive: true }));

test('values are escaped, unless they are marked safe', () => {
  const data = { html: '<i>&"caf\u00e9"</i>' };
  const escaped = template.render('{{ html }}', data);
  assert.equal(/[<>"]/.test(escaped), false);
  assert.match(escaped, /caf\u00e9/);
  assert.equal(template.render('{{ html | safe }}', data), data.html);
});

test('conditions, loops, nested values and filters', () => {
  const source = '{% if on %}{% for u in users %}{{ u.name | upper }},{% endfor %}' +
    '{% else %}off{% endif %}{{ none | default("-") }}';
  const users = [{ name: 'ann' }, { name: 'bo' }];
  assert.equal(template.render(source, { on: true, users }), 'ANN,BO,-');
  assert.equal(template.render(source, { on: false }), 'off-');
  assert.equal(template.render('plain'), 'plain');
  assert.equal(template.render(''), '');
});

test('half of a surrogate pair becomes U+FFFD', () => {
  const half = '\u{1f36a}'.slice(0, 1);
  assert.equal(template.render('{{ a }}', { a: 'x', unused: half }), 'x');
  const data = { a: `1${half}${half}2\u{1f36a}`, b: '\\ud83d' };
  assert.equal(template.render('{{ a }} {{ b }}', data), '1\ufffd\ufffd2\u{1f36a} \\ud83d');
});

test('files, with includes and inheritance', () => {
  const items = [{ name: 'a' }, { name: '<' }];
  assert.equal(template.renderFile(file('list.html'), { items }), '<li>a</li><li>&lt;</li>');
  assert.equal(template.renderFile(file('page.html')), '<b>page</b>');
});

test('includeRoot confines the includes', () => {
  assert.equal(template.renderFile(file('escape.html')), 'outside');
  const forbidden = { code: 'FORBIDDEN' };
  assert.throws(() => template.renderFile(file('escape.html'), {}, { includeRoot: root }), forbidden);
  const options = { includeRoot: root };
  const source = '{% include "item.html" %}';
  assert.equal(template.render(source, { item: { name: 'x' } }, options), '<li>x</li>');
  assert.throws(() => template.render('{% include "../outside.html" %}', {}, options), forbidden);
});

test('errors tell what is wrong and where', () => {
  assert.throws(() => template.render('caf\u00e9 {% if a %}x'), (error) => {
    assert.ok(error instanceof Error);
    assert.deepEqual([error.code, error.offset, error.file], ['UNCLOSED_BLOCK', 6, undefined]);
    return true;
  });
  assert.throws(() => template.renderFile(file('broken.html')), (error) => {
    assert.deepEqual([error.code, error.offset], ['UNCLOSED_TAG', 3]);
    assert.equal(path.basename(error.file), 'broken.html');
    return true;
  });
  assert.throws(() => template.renderFile(file('missing.html')), { code: 'IO' });
});

test('arguments are checked', () => {
  assert.throws(() => template.render(7), /must be a string/);
  assert.throws(() => template.render('a\0b'), /NUL/);
  assert.throws(() => template.render('', []), /must be an object/);
  assert.throws(() => template.render('', { a: 'x\0y' }), /NUL/);
  assert.equal(template.render('{{ a }}', { a: '\\u0000' }), '\\u0000');
  assert.throws(() => template.render('', { a: 1n }), TypeError);
  assert.throws(() => template.render('', {}, { includeRoot: '' }), /includeRoot/);
});
