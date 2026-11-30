'use strict';
// Module surface tests: CommonJS and ESM entry points, package self-reference, and package.json shape.

const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');

const pkgRoot = path.join(__dirname, '..');
const m = require('../index.js');

test('CommonJS entry exports CadiClient, CadiError and default', () => {
  assert.deepEqual(Object.keys(m).sort(), ['CadiClient', 'CadiError', 'default']);
  assert.equal(m.default, m.CadiClient);
  assert.equal(typeof m.CadiClient, 'function');
  assert.equal(typeof m.CadiError, 'function');
});

test('ESM entry (index.mjs) re-exports the same classes', async () => {
  const e = await import('../index.mjs');
  assert.equal(e.default, m.CadiClient);
  assert.equal(e.CadiClient, m.CadiClient);
  assert.equal(e.CadiError, m.CadiError);
});

test('package self-reference resolves via the exports map (CJS and ESM)', async () => {
  const selfCjs = require('cadicont');
  assert.equal(selfCjs.CadiClient, m.CadiClient);
  const selfEsm = await import('cadicont');
  assert.equal(selfEsm.default, m.CadiClient);
});

test('ESM default export is usable as a class', async () => {
  const e = await import('../index.mjs');
  const c = new e.default({ baseUrl: 'http://h:1/' });
  assert.equal(c.baseUrl, 'http://h:1');
  assert.ok(c instanceof m.CadiClient);
});

test('package.json has the required metadata and no dependencies', () => {
  const pkg = JSON.parse(fs.readFileSync(path.join(pkgRoot, 'package.json'), 'utf8'));
  assert.equal(pkg.name, 'cadicont');
  assert.equal(pkg.version, '0.1.0');
  assert.equal(pkg.license, 'MIT');
  assert.equal(pkg.main, './index.js');
  assert.equal(pkg.types, './index.d.ts');
  assert.deepEqual(pkg.exports['.'], {
    types: './index.d.ts',
    import: './index.mjs',
    require: './index.js',
  });
  assert.equal(pkg.engines.node, '>=18');
  assert.equal(pkg.scripts.test, 'node --test');
  assert.equal('dependencies' in pkg, false);
  assert.equal('devDependencies' in pkg, false);
});

test('type declarations and README are shipped in the package directory', () => {
  assert.equal(fs.existsSync(path.join(pkgRoot, 'index.d.ts')), true);
  assert.equal(fs.existsSync(path.join(pkgRoot, 'README.md')), true);
});
