'use strict';

// Integration tests against a live CadiCont server.
// Runs only when CADICONT_URL is set (CADICONT_TOKEN is used if set); otherwise every test is skipped.

const { test, before, after } = require('node:test');
const assert = require('node:assert/strict');
const { CadiClient, CadiError } = require('../index.js');

const URL_ = process.env.CADICONT_URL;
const skip = URL_ ? false : 'CADICONT_URL not set';
const P = `nodetest/${Date.now()}/`;

let client;
const created = new Set();

// Namespaced key under the unique test prefix; recorded for cleanup.
function k(name) {
  const key = P + name;
  created.add(key);
  return key;
}

before(() => {
  if (!URL_) return;
  client = new CadiClient({ baseUrl: URL_, token: process.env.CADICONT_TOKEN || undefined });
});

after(async () => {
  if (!client || created.size === 0) return;
  await client.batch([...created].map((key) => ({ op: 'delete', key })));
  created.clear();
});

test('health reports status ok', { skip }, async () => {
  const h = await client.health();
  assert.equal(h.status, 'ok');
});

test('put, get, has and delete round trip', { skip }, async () => {
  for (const name of ['a/b', '✓', 'plain']) {
    const key = k(name);
    const value = 'value of ' + name;
    await client.put(key, value);
    assert.equal(await client.has(key), true, key);
    assert.equal(await client.get(key), value, key);
    await client.delete(key);
    assert.equal(await client.has(key), false, key);
    assert.equal(await client.get(key), null, key);
  }
});

test('dot and dot-dot keys round trip (global keys; prior values restored)', { skip }, async () => {
  for (const key of ['.', '..']) {
    const prior = await client.getBuffer(key);
    try {
      const value = 'dot-test ' + key;
      await client.put(key, value);
      assert.equal(await client.get(key), value, key);
      await client.delete(key);
      assert.equal(await client.get(key), null, key);
    } finally {
      if (prior) await client.put(key, prior);
      else await client.delete(key);
    }
  }
});

test('getJSON round trip of an object', { skip }, async () => {
  const key = k('json');
  const obj = { name: 'cadi', n: 3, list: [1, 'two', null], nested: { ok: true } };
  await client.put(key, obj);
  assert.deepEqual(await client.getJSON(key), obj);
});

test('Buffer put and getBuffer return identical bytes', { skip }, async () => {
  const key = k('binary');
  const bytes = Buffer.from([0, 1, 2, 254, 255, 0x80]);
  await client.put(key, bytes);
  const got = await client.getBuffer(key);
  assert.equal(Buffer.isBuffer(got), true);
  assert.deepEqual(got, bytes);
});

test('mget and mgetBuffer return values in key order with nulls for missing keys', { skip }, async () => {
  const k1 = k('mget/text');
  const k2 = k('mget/binary');
  const missing = k('mget/missing');
  await client.put(k1, 'one');
  await client.put(k2, Buffer.from([0, 255, 7]));

  assert.deepEqual(await client.mget([k1, missing]), ['one', null]);

  const bufs = await client.mgetBuffer([k1, k2, missing]);
  assert.equal(bufs.length, 3);
  assert.deepEqual(bufs[0], Buffer.from('one'));
  assert.deepEqual(bufs[1], Buffer.from([0, 255, 7]));
  assert.equal(bufs[2], null);
});

test('batch with utf8 values and objects, then delete op, verified with get', { skip }, async () => {
  const k1 = k('batch/text');
  const k2 = k('batch/object');
  const k3 = k('batch/number');
  const res = await client.batch([
    { op: 'put', key: k1, value: 'batch-utf8' },
    { op: 'put', key: k2, value: { x: 1 } },
    { op: 'put', key: k3, value: 42 },
  ]);
  assert.equal(res.applied, 3);
  assert.equal(await client.get(k1), 'batch-utf8');
  assert.deepEqual(await client.getJSON(k2), { x: 1 });
  assert.equal(await client.get(k3), '42');

  await client.batch([{ op: 'delete', key: k3 }]);
  assert.equal(await client.get(k3), null);
});

test('batch containing a Buffer (base64 mode) stores exact bytes and handles non-ASCII keys', { skip }, async () => {
  const k1 = k('batch/bin/✓');
  const k2 = k('batch/bin/text');
  const bytes = Buffer.from([0, 255, 1]);
  const res = await client.batch([
    { op: 'put', key: k1, value: bytes },
    { op: 'put', key: k2, value: 'text' },
  ]);
  assert.equal(res.applied, 2);
  assert.deepEqual(await client.getBuffer(k1), bytes);
  assert.equal(await client.get(k2), 'text');
});

test('scan pages through a prefix with limit and follows next', { skip }, async () => {
  const names = ['scan/0', 'scan/1', 'scan/2', 'scan/3', 'scan/4'];
  const ops = names.map((n) => ({ op: 'put', key: k(n), value: 'v-' + n }));
  await client.batch(ops);
  const prefix = P + 'scan/';
  const expected = names.map((n) => P + n);

  const collected = [];
  let page = await client.scan({ prefix, limit: 2 });
  assert.ok(page.items.length <= 2);
  assert.notEqual(page.next, null);
  collected.push(...page.items.map((it) => it.key));
  while (page.next !== null) {
    page = await client.scan({ prefix, limit: 2, start: page.next });
    assert.ok(page.items.length <= 2);
    collected.push(...page.items.map((it) => it.key));
  }
  assert.deepEqual(collected, expected);
});

test('scanAll yields every key under the prefix in ascending order', { skip }, async () => {
  const prefix = P + 'scan/';
  const keys = [];
  for await (const item of client.scanAll({ prefix, limit: 2 })) {
    keys.push(item.key);
  }
  const expected = ['scan/0', 'scan/1', 'scan/2', 'scan/3', 'scan/4'].map((n) => P + n);
  assert.deepEqual(keys, expected);
  assert.deepEqual(keys, [...keys].sort());
});

test('stats reports numeric puts', { skip }, async () => {
  const s = await client.stats();
  assert.equal(typeof s.puts, 'number');
});

test('get of a missing key returns null', { skip }, async () => {
  assert.equal(await client.get(k('never-written-' + Date.now())), null);
});

test("put with an empty key rejects with CadiError status 400", { skip }, async () => {
  await assert.rejects(async () => client.put('', 'x'), (err) => {
    assert.ok(err instanceof CadiError);
    assert.equal(err.status, 400);
    return true;
  });
});

test('purge removes a key and returns a receipt', { skip }, async () => {
  const key = k('purge');
  await client.put(key, 'secret');
  const r = await client.purge(key);
  assert.equal(r.keys, 1);
  assert.ok(Array.isArray(r.rewritten) && Array.isArray(r.files_removed));
  assert.equal(await client.get(key), null);
});
