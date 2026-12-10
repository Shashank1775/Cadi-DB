'use strict';

// Key addressing, value conversion, and per-method behaviour of the KV API.
// Runs against the local mock server; no CadiCont server required.

const { test, before, after, beforeEach } = require('node:test');
const assert = require('node:assert/strict');
const { CadiClient } = require('../index.js');
const { startMockServer } = require('./mock-server.js');

let mock;
let client;

before(async () => {
  mock = await startMockServer();
});

after(async () => {
  await mock.close();
});

beforeEach(() => {
  mock.reset();
  client = new CadiClient({ baseUrl: mock.url });
});

const OCTET = 'application/octet-stream';
const JSON_CT = 'application/json';

// [key, expected raw request url]
const KEY_CASES = [
  ['a/b', '/v1/kv/a%2Fb'],
  ['a b', '/v1/kv/a%20b'],
  ['✓', '/v1/kv/%E2%9C%93'],
  ['a%b', '/v1/kv/a%25b'],
  ['a+b', '/v1/kv/a%2Bb'],
  ['a?b#c', '/v1/kv/a%3Fb%23c'],
  ['...', '/v1/kv/...'],
  ['/a', '/v1/kv/%2Fa'],
  ['a/../b', '/v1/kv/a%2F..%2Fb'],
  ['', '/v1/kv/'],
  ['.', '/v1/kv?key=.'],
  ['..', '/v1/kv?key=..'],
];

test('get encodes every key into the expected URL', async () => {
  for (const [key, url] of KEY_CASES) {
    mock.reply(200, 'v');
    assert.equal(await client.get(key), 'v', `get(${JSON.stringify(key)})`);
    assert.equal(mock.last().method, 'GET');
    assert.equal(mock.last().url, url, `url for ${JSON.stringify(key)}`);
  }
  assert.equal(mock.requests.length, KEY_CASES.length);
});

test('put, delete and has use the same key addressing', async () => {
  mock.reply(204);
  await client.put('..', 'x');
  assert.equal(mock.last().method, 'PUT');
  assert.equal(mock.last().url, '/v1/kv?key=..');

  mock.reply(204);
  await client.delete('.');
  assert.equal(mock.last().method, 'DELETE');
  assert.equal(mock.last().url, '/v1/kv?key=.');

  mock.reply(200);
  assert.equal(await client.has('a/b'), true);
  assert.equal(mock.last().method, 'HEAD');
  assert.equal(mock.last().url, '/v1/kv/a%2Fb');
});

test('non-string keys reject with TypeError and send no request', async () => {
  const calls = [
    () => client.get(1),
    () => client.getBuffer(null),
    () => client.getJSON({}),
    () => client.put(undefined, 'v'),
    () => client.delete(42),
    () => client.has(true),
  ];
  for (const call of calls) {
    await assert.rejects(async () => call(), TypeError);
  }
  assert.equal(mock.requests.length, 0);
});

test('get returns UTF-8 text, null on 404, and empty string for empty body', async () => {
  mock.reply(200, 'hello');
  assert.equal(await client.get('k'), 'hello');

  mock.reply(200, Buffer.from('héllo ✓', 'utf8'));
  assert.equal(await client.get('k'), 'héllo ✓');

  mock.reply(404, { error: 'not found' });
  assert.equal(await client.get('k'), null);

  mock.reply(200, '');
  assert.equal(await client.get('k'), '');
});

test('getBuffer returns raw bytes and null on 404', async () => {
  mock.reply(200, Buffer.from([0, 255, 1, 2]));
  const buf = await client.getBuffer('k');
  assert.equal(Buffer.isBuffer(buf), true);
  assert.deepEqual(buf, Buffer.from([0, 255, 1, 2]));

  mock.reply(404, { error: 'not found' });
  assert.equal(await client.getBuffer('k'), null);
});

test('getJSON parses JSON, returns null on 404, and rejects on invalid JSON', async () => {
  mock.reply(200, '{"a":[1,2],"b":null}');
  assert.deepEqual(await client.getJSON('k'), { a: [1, 2], b: null });

  mock.reply(404, { error: 'not found' });
  assert.equal(await client.getJSON('k'), null);

  mock.reply(200, 'not json');
  await assert.rejects(async () => client.getJSON('k'), SyntaxError);
});

test('put converts values to bytes with the right content type', async () => {
  const cases = [
    ['hello', Buffer.from('hello'), OCTET],
    ['', Buffer.alloc(0), OCTET],
    [Buffer.from([0, 1, 255]), Buffer.from([0, 1, 255]), OCTET],
    [new Uint8Array([9, 1, 2, 3, 9]).subarray(1, 4), Buffer.from([1, 2, 3]), OCTET],
    [{ a: 1 }, Buffer.from('{"a":1}'), JSON_CT],
    [[1, 'x'], Buffer.from('[1,"x"]'), JSON_CT],
    [42, Buffer.from('42'), JSON_CT],
    [true, Buffer.from('true'), JSON_CT],
    [false, Buffer.from('false'), JSON_CT],
    [null, Buffer.from('null'), JSON_CT],
  ];
  for (const [value, expectedBytes, contentType] of cases) {
    mock.reply(204);
    const result = await client.put('k', value);
    assert.equal(result, undefined);
    const rec = mock.last();
    assert.equal(rec.method, 'PUT');
    assert.equal(rec.url, '/v1/kv/k');
    assert.equal(rec.headers['content-type'], contentType, `content-type for ${JSON.stringify(value)}`);
    assert.deepEqual(rec.body, expectedBytes, `body for ${JSON.stringify(value)}`);
  }
});

test('put with undefined value rejects with TypeError and sends no request', async () => {
  await assert.rejects(async () => client.put('k', undefined), TypeError);
  assert.equal(mock.requests.length, 0);
});

test('delete resolves undefined on 204 and uses DELETE', async () => {
  mock.reply(204);
  const result = await client.delete('k');
  assert.equal(result, undefined);
  assert.equal(mock.last().method, 'DELETE');
  assert.equal(mock.last().url, '/v1/kv/k');
});

test('has returns true on 200 and false on 404, using HEAD', async () => {
  mock.reply(200, '');
  assert.equal(await client.has('k'), true);
  assert.equal(mock.last().method, 'HEAD');

  mock.reply(404);
  assert.equal(await client.has('k'), false);
  assert.equal(mock.last().method, 'HEAD');
});

test('token sends Bearer authorization on get, put, delete and has', async () => {
  const authed = new CadiClient({ baseUrl: mock.url, token: 'secret' });

  mock.reply(200, 'v');
  await authed.get('k');
  assert.equal(mock.last().headers.authorization, 'Bearer secret');

  mock.reply(204);
  await authed.put('k', 'v');
  assert.equal(mock.last().headers.authorization, 'Bearer secret');

  mock.reply(204);
  await authed.delete('k');
  assert.equal(mock.last().headers.authorization, 'Bearer secret');

  mock.reply(200);
  await authed.has('k');
  assert.equal(mock.last().headers.authorization, 'Bearer secret');
});

test('no authorization header without a token or with an empty token', async () => {
  mock.reply(200, 'v');
  await client.get('k');
  assert.equal(mock.last().headers.authorization, undefined);

  const emptyToken = new CadiClient({ baseUrl: mock.url, token: '' });
  mock.reply(200, 'v');
  await emptyToken.get('k');
  assert.equal(mock.last().headers.authorization, undefined);
});

test('baseUrl defaults, strips trailing slashes, and keeps a base path', async () => {
  assert.equal(new CadiClient().baseUrl, 'http://localhost:7070');
  assert.equal(new CadiClient({ baseUrl: 'http://x:1///' }).baseUrl, 'http://x:1');

  const prefixed = new CadiClient({ baseUrl: mock.url + '/prefix/' });
  mock.reply(200, 'v');
  await prefixed.get('k');
  assert.equal(mock.last().url, '/prefix/v1/kv/k');
});
