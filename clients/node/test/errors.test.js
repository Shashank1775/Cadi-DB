'use strict';

// Error mapping, timeouts, network failures and fetch call shape.

const { test, before, after, beforeEach } = require('node:test');
const assert = require('node:assert/strict');
const { CadiClient, CadiError } = require('../index.js');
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

// Builds a fake fetch that records its arguments and answers with the given Response factory.
function recordingFetch(makeResponse) {
  const calls = [];
  const fn = async (url, init) => {
    calls.push({ url, init });
    return makeResponse();
  };
  fn.calls = calls;
  return fn;
}

test('CadiError sets name, status, code, body and cause', () => {
  const e = new CadiError('m', 418);
  assert.ok(e instanceof Error);
  assert.ok(e instanceof CadiError);
  assert.equal(e.name, 'CadiError');
  assert.equal(e.message, 'm');
  assert.equal(e.status, 418);
  assert.equal(e.code, undefined);
  assert.equal(e.body, undefined);

  const cause = new Error('root cause');
  const t = new CadiError('m', 0, { code: 'ETIMEOUT', body: 'b', cause });
  assert.equal(t.status, 0);
  assert.equal(t.code, 'ETIMEOUT');
  assert.equal(t.body, 'b');
  assert.equal(t.cause, cause);
});

test('HTTP JSON error exposes the error field as message and the raw body', async () => {
  mock.reply(400, { error: 'empty key' });
  await assert.rejects(client.put('', 'v'), (err) => {
    assert.ok(err instanceof CadiError);
    assert.equal(err.status, 400);
    assert.equal(err.message, 'empty key');
    assert.equal(err.body, '{"error":"empty key"}');
    assert.equal(err.code, undefined);
    return true;
  });
});

test('non-JSON or unusual error bodies fall back to the HTTP status message', async () => {
  mock.reply(500, 'boom');
  await assert.rejects(client.get('k'), (err) => {
    assert.ok(err instanceof CadiError);
    assert.equal(err.status, 500);
    assert.equal(err.message, 'HTTP 500');
    assert.equal(err.body, 'boom');
    return true;
  });

  mock.reply(405, 'Method Not Allowed');
  await assert.rejects(client.delete('k'), (err) => {
    assert.equal(err.status, 405);
    assert.equal(err.message, 'HTTP 405');
    return true;
  });

  mock.reply(500, { error: 5 });
  await assert.rejects(client.get('k'), (err) => {
    assert.equal(err.status, 500);
    assert.equal(err.message, 'HTTP 500');
    return true;
  });

  mock.reply(503, { error: 'database closed' });
  await assert.rejects(client.put('k', 'v'), (err) => {
    assert.equal(err.message, 'database closed');
    assert.equal(err.status, 503);
    return true;
  });
});

test('get, getBuffer and getJSON reject on 500 instead of returning null', async () => {
  for (const method of ['get', 'getBuffer', 'getJSON']) {
    mock.reply(500, { error: 'broken' });
    await assert.rejects(client[method]('k'), (err) => {
      assert.ok(err instanceof CadiError, method);
      assert.equal(err.status, 500, method);
      assert.equal(err.message, 'broken', method);
      return true;
    });
  }
});

test('has rejects on 500 with the HTTP status message', async () => {
  mock.reply(500, { error: 'broken' });
  await assert.rejects(client.has('k'), (err) => {
    assert.ok(err instanceof CadiError);
    assert.equal(err.status, 500);
    assert.equal(err.message, 'HTTP 500');
    return true;
  });
});

test('delete rejects on 404 (only get, getBuffer, getJSON and has map 404)', async () => {
  mock.reply(404, { error: 'not found' });
  await assert.rejects(client.delete('k'), (err) => {
    assert.ok(err instanceof CadiError);
    assert.equal(err.status, 404);
    assert.equal(err.message, 'not found');
    return true;
  });
});

test('timeout against a slow real server rejects with ETIMEOUT', async () => {
  const slow = new CadiClient({ baseUrl: mock.url, timeoutMs: 50 });
  mock.reply(200, 'late', { delayMs: 1000 });
  await assert.rejects(slow.get('k'), (err) => {
    assert.ok(err instanceof CadiError);
    assert.equal(err.status, 0);
    assert.equal(err.code, 'ETIMEOUT');
    assert.equal(err.message, 'request timed out after 50ms');
    return true;
  });
});

test('timeout with a fake fetch that honours the abort signal rejects with ETIMEOUT', async () => {
  const hangingFetch = (url, init) =>
    new Promise((_, reject) => {
      init.signal.addEventListener('abort', () => {
        const e = new Error('This operation was aborted');
        e.name = 'AbortError';
        reject(e);
      });
    });
  const c = new CadiClient({ baseUrl: 'http://h:1', fetch: hangingFetch, timeoutMs: 30 });
  await assert.rejects(c.has('k'), (err) => {
    assert.ok(err instanceof CadiError);
    assert.equal(err.code, 'ETIMEOUT');
    assert.equal(err.status, 0);
    assert.equal(err.message, 'request timed out after 30ms');
    return true;
  });
});

test('default timeout attaches an AbortSignal to the fetch init', async () => {
  const f = recordingFetch(() => new Response('v', { status: 200 }));
  const c = new CadiClient({ baseUrl: 'http://h:1', fetch: f });
  assert.equal(await c.get('k'), 'v');
  const init = f.calls[0].init;
  assert.ok(init.signal instanceof AbortSignal);
});

test('timeoutMs 0 disables the timeout (no signal on the fetch init)', async () => {
  const f = recordingFetch(() => new Response('v', { status: 200 }));
  const c = new CadiClient({ baseUrl: 'http://h:1', timeoutMs: 0, fetch: f });
  assert.equal(await c.get('k'), 'v');
  assert.equal(f.calls[0].init.signal, undefined);
});

test('network error from fetch rejects with ENETWORK and keeps the cause', async () => {
  const orig = new TypeError('fetch failed');
  const c = new CadiClient({
    baseUrl: 'http://h:1',
    fetch: async () => {
      throw orig;
    },
  });
  await assert.rejects(c.get('k'), (err) => {
    assert.ok(err instanceof CadiError);
    assert.equal(err.status, 0);
    assert.equal(err.code, 'ENETWORK');
    assert.equal(err.message, 'network error: fetch failed');
    assert.equal(err.cause, orig);
    return true;
  });
});

test('network error from a real closed port rejects with ENETWORK', async () => {
  const dead = await startMockServer();
  const deadUrl = dead.url;
  await dead.close();

  const c = new CadiClient({ baseUrl: deadUrl });
  await assert.rejects(c.get('k'), (err) => {
    assert.ok(err instanceof CadiError);
    assert.equal(err.code, 'ENETWORK');
    assert.equal(err.status, 0);
    assert.ok(err.message.startsWith('network error: '), err.message);
    return true;
  });
});

test('fake fetch receives the full URL, method, headers and body for put', async () => {
  const f = recordingFetch(() => new Response(null, { status: 204 }));
  const c = new CadiClient({ baseUrl: 'http://h:9', token: 't', fetch: f });
  await c.put('a/b', 'v');

  assert.equal(f.calls.length, 1);
  const { url, init } = f.calls[0];
  assert.equal(url, 'http://h:9/v1/kv/a%2Fb');
  assert.equal(init.method, 'PUT');
  assert.equal(init.headers.Authorization, 'Bearer t');
  assert.equal(init.headers['Content-Type'], 'application/octet-stream');
  assert.equal(Buffer.from(init.body).toString(), 'v');
});
