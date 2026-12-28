'use strict';
// Tests for the bulk and admin surface of the cadicont client: mget, mgetBuffer, batch,
// scan, scanAll, stats, health, flush, compact, purge, setBloom. Runs against the mock HTTP server.

const { test, describe, before, after, beforeEach } = require('node:test');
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

const b64 = (s) => Buffer.from(s, 'utf8').toString('base64');

async function collect(iterable) {
  const out = [];
  for await (const item of iterable) out.push(item);
  return out;
}

// Validator for assert.rejects: a CadiError with the given status and message.
function cadiError(status, message) {
  return (err) => {
    assert.ok(err instanceof CadiError, `expected CadiError, got ${err && err.name}: ${err && err.message}`);
    assert.equal(err.name, 'CadiError');
    assert.equal(err.status, status);
    if (message !== undefined) assert.equal(err.message, message);
    return true;
  };
}

describe('mget', () => {
  test('sends utf8 keys and returns values as-is', async () => {
    mock.reply(200, { values: ['1', null, 'x'] });
    const res = await client.mget(['a', 'b/c', '✓']);
    assert.deepEqual(res, ['1', null, 'x']);
    const r = mock.last();
    assert.equal(r.method, 'POST');
    assert.equal(r.url, '/v1/mget');
    assert.equal(r.headers['content-type'], 'application/json');
    assert.deepEqual(r.json(), { keys: ['a', 'b/c', '✓'], encoding: 'utf8' });
  });

  test('empty key list is sent as an empty array', async () => {
    mock.reply(200, { values: [] });
    const res = await client.mget([]);
    assert.deepEqual(res, []);
    assert.deepEqual(mock.last().json().keys, []);
  });

  test('non-array or non-string keys reject with TypeError and send nothing', async () => {
    await assert.rejects(async () => client.mget('a'), TypeError);
    await assert.rejects(async () => client.mget(['a', 1]), TypeError);
    assert.equal(mock.requests.length, 0);
  });
});

describe('mgetBuffer', () => {
  test('base64 encodes keys and decodes values to Buffers', async () => {
    mock.reply(200, { values: ['AP8=', null] });
    const res = await client.mgetBuffer(['a', '✓']);
    assert.equal(Buffer.isBuffer(res[0]), true);
    assert.deepEqual([...res[0]], [0, 255]);
    assert.equal(res[1], null);
    const r = mock.last();
    assert.equal(r.method, 'POST');
    assert.equal(r.url, '/v1/mget');
    assert.deepEqual(r.json(), {
      keys: [Buffer.from('a').toString('base64'), Buffer.from('✓', 'utf8').toString('base64')],
      encoding: 'base64',
    });
  });
});

describe('batch', () => {
  test('utf8 encoding converts values as documented', async () => {
    mock.reply(200, { applied: 6 });
    const res = await client.batch([
      { op: 'put', key: 'a', value: '1' },
      { op: 'put', key: 'j', value: { x: 1 } },
      { op: 'put', key: 'n', value: null },
      { op: 'put', key: 'num', value: 5 },
      { op: 'put', key: 'b', value: true },
      { op: 'delete', key: 'd', value: 'ignored' },
    ]);
    assert.deepEqual(res, { applied: 6 });
    const r = mock.last();
    assert.equal(r.method, 'POST');
    assert.equal(r.url, '/v1/batch');
    assert.equal(r.headers['content-type'], 'application/json');
    assert.deepEqual(r.json(), {
      ops: [
        { op: 'put', key: 'a', value: '1' },
        { op: 'put', key: 'j', value: '{"x":1}' },
        { op: 'put', key: 'n', value: 'null' },
        { op: 'put', key: 'num', value: '5' },
        { op: 'put', key: 'b', value: 'true' },
        { op: 'delete', key: 'd' },
      ],
      encoding: 'utf8',
    });
    assert.equal('value' in r.json().ops[5], false);
  });

  test('switches to base64 when any put value is a Buffer', async () => {
    mock.reply(200, { applied: 4 });
    await client.batch([
      { op: 'put', key: 'k✓', value: Buffer.from([0, 1]) },
      { op: 'put', key: 's', value: 'hé' },
      { op: 'put', key: 'o', value: { a: 1 } },
      { op: 'delete', key: 'd' },
    ]);
    assert.deepEqual(mock.last().json(), {
      ops: [
        { op: 'put', key: b64('k✓'), value: 'AAE=' },
        { op: 'put', key: b64('s'), value: b64('hé') },
        { op: 'put', key: b64('o'), value: b64('{"a":1}') },
        { op: 'delete', key: b64('d') },
      ],
      encoding: 'base64',
    });
  });

  test('switches to base64 when any put value is a Uint8Array', async () => {
    mock.reply(200, { applied: 1 });
    await client.batch([{ op: 'put', key: 'u', value: new Uint8Array([7]) }]);
    assert.deepEqual(mock.last().json(), {
      ops: [{ op: 'put', key: b64('u'), value: 'Bw==' }],
      encoding: 'base64',
    });
  });

  test('empty batch is sent with empty ops and returns applied 0', async () => {
    mock.reply(200, { applied: 0 });
    const res = await client.batch([]);
    assert.deepEqual(res, { applied: 0 });
    assert.deepEqual(mock.last().json(), { ops: [], encoding: 'utf8' });
  });

  test('invalid ops reject with TypeError and send nothing', async () => {
    await assert.rejects(async () => client.batch('x'), TypeError);
    await assert.rejects(async () => client.batch([{ op: 'nope', key: 'a' }]), TypeError);
    await assert.rejects(async () => client.batch([{ op: 'put', key: 'a' }]), TypeError);
    await assert.rejects(async () => client.batch([{ op: 'delete', key: 5 }]), TypeError);
    assert.equal(mock.requests.length, 0);
  });

  test('server error is surfaced as CadiError with the server message', async () => {
    mock.reply(413, { error: 'batch too large' });
    await assert.rejects(
      async () => client.batch([{ op: 'put', key: 'a', value: '1' }]),
      cadiError(413, 'batch too large'),
    );
  });
});

describe('scan', () => {
  test('no options requests /v1/scan with no query string', async () => {
    mock.reply(200, { items: [], next: null });
    const res = await client.scan();
    assert.deepEqual(res, { items: [], next: null });
    const r = mock.last();
    assert.equal(r.url, '/v1/scan');
    assert.equal(r.method, 'GET');
  });

  test('all options are encoded in order with keys_only=true', async () => {
    mock.reply(200, { items: [], next: null });
    await client.scan({ prefix: 'p/', start: 'p/a', end: 'p/z', limit: 10, keysOnly: true });
    assert.equal(mock.last().url, '/v1/scan?prefix=p%2F&start=p%2Fa&end=p%2Fz&limit=10&keys_only=true');
  });

  test('keysOnly false is not sent; spaces become +', async () => {
    mock.reply(200, { items: [], next: null });
    await client.scan({ prefix: 'a b', keysOnly: false });
    const r = mock.last();
    assert.equal(r.url, '/v1/scan?prefix=a+b');
    assert.equal(r.query.get('prefix'), 'a b');
    assert.equal(r.query.has('keys_only'), false);
  });

  test('only limit is sent when that is the only option', async () => {
    mock.reply(200, { items: [], next: null });
    await client.scan({ limit: 5 });
    assert.equal(mock.last().url, '/v1/scan?limit=5');
  });

  test('response is passed through as-is', async () => {
    mock.reply(200, { items: [{ key: 'a', value: '1' }], next: 'b' });
    const res = await client.scan({ limit: 1 });
    assert.deepEqual(res, { items: [{ key: 'a', value: '1' }], next: 'b' });
  });
});

describe('scanAll', () => {
  const data = ['a', 'b', 'c', 'd', 'e'];

  // Server-like handler: pages through `data` honouring start and limit.
  function pagingHandler(rec) {
    const start = rec.query.get('start') || '';
    const limit = Number(rec.query.get('limit'));
    const rest = data.filter((k) => k >= start);
    const page = rest.slice(0, limit);
    const next = rest.length > limit ? rest[limit] : null;
    return { status: 200, body: { items: page.map((k) => ({ key: k, value: 'v' + k })), next } };
  }

  test('paginates until next is null and yields every item in order', async () => {
    mock.handler = pagingHandler;
    const items = await collect(client.scanAll({ limit: 2 }));
    assert.deepEqual(
      items.map((i) => i.key),
      ['a', 'b', 'c', 'd', 'e'],
    );
    assert.equal(items[0].value, 'va');
    assert.equal(mock.requests.length, 3);
    assert.equal(mock.requests[0].query.has('start'), false);
    assert.equal(mock.requests[1].query.get('start'), 'c');
    assert.equal(mock.requests[2].query.get('start'), 'e');
    for (const r of mock.requests) assert.equal(r.query.get('limit'), '2');
  });

  test('default page size is 1000 and prefix/end/keysOnly are kept on every request', async () => {
    let calls = 0;
    mock.handler = () => {
      calls++;
      if (calls === 1) return { status: 200, body: { items: [{ key: 'pa' }], next: 'pb' } };
      return { status: 200, body: { items: [], next: null } };
    };
    const items = await collect(client.scanAll({ prefix: 'p', end: 'q', keysOnly: true }));
    assert.deepEqual(items, [{ key: 'pa' }]);
    assert.equal(mock.requests.length, 2);
    assert.equal(mock.requests[0].query.get('limit'), '1000');
    assert.equal(mock.requests[1].query.get('start'), 'pb');
    for (const r of mock.requests) {
      assert.equal(r.query.get('prefix'), 'p');
      assert.equal(r.query.get('end'), 'q');
      assert.equal(r.query.get('keys_only'), 'true');
    }
  });

  test('initial start option is used for the first request', async () => {
    mock.handler = pagingHandler;
    const items = await collect(client.scanAll({ start: 'c', limit: 10 }));
    assert.deepEqual(
      items.map((i) => i.key),
      ['c', 'd', 'e'],
    );
    assert.equal(mock.requests[0].query.get('start'), 'c');
    assert.equal(mock.requests[0].query.get('limit'), '10');
  });

  test('empty first page yields nothing and makes exactly one request', async () => {
    mock.reply(200, { items: [], next: null });
    const items = await collect(client.scanAll({ prefix: 'none/' }));
    assert.deepEqual(items, []);
    assert.equal(mock.requests.length, 1);
  });
});

describe('stats', () => {
  test('returns the full stats object', async () => {
    const stats = {
      memtable_bytes: 1,
      memtable_entries: 2,
      immutable_memtables: 0,
      tables: 3,
      tables_per_tier: [1, 2],
      table_bytes: 4,
      table_entries: 5,
      next_file_num: 6,
      bloom_enabled: true,
      sync_mode: 'always',
      auto_compaction: true,
      gets: 7,
      puts: 8,
      deletes: 9,
      batches: 10,
      scans: 11,
      write_groups: 12,
      wal_syncs: 13,
      wal_bytes: 14,
      write_stalls: 15,
      flushes: 16,
      compactions: 17,
      compaction_bytes_written: 18,
      purges: 24,
      table_probes: 19,
      bloom_checks: 20,
      bloom_negatives: 21,
      bloom_false_positives: 22,
      table_block_reads: 23,
    };
    assert.equal(Object.keys(stats).length, 29);
    mock.reply(200, stats);
    const res = await client.stats();
    assert.deepEqual(res, stats);
    const r = mock.last();
    assert.equal(r.url, '/v1/stats');
    assert.equal(r.method, 'GET');
  });

  test('401 rejects with CadiError carrying the server message', async () => {
    mock.reply(401, { error: 'unauthorized' });
    await assert.rejects(async () => client.stats(), cadiError(401, 'unauthorized'));
  });
});

describe('health', () => {
  test('returns status and version', async () => {
    mock.reply(200, { status: 'ok', version: 'dev' });
    const res = await client.health();
    assert.deepEqual(res, { status: 'ok', version: 'dev' });
    assert.equal(mock.last().url, '/health');
    assert.equal(mock.last().method, 'GET');
  });

  test('sends the bearer token when configured', async () => {
    const authed = new CadiClient({ baseUrl: mock.url, token: 'tok' });
    mock.reply(200, { status: 'ok', version: 'dev' });
    await authed.health();
    assert.equal(mock.last().headers['authorization'], 'Bearer tok');
  });
});

describe('admin: flush, compact, setBloom', () => {
  test('flush resolves undefined and POSTs an empty body', async () => {
    mock.reply(200, { ok: true });
    const res = await client.flush();
    assert.equal(res, undefined);
    const r = mock.last();
    assert.equal(r.method, 'POST');
    assert.equal(r.url, '/v1/admin/flush');
    assert.equal(r.body.length, 0);
  });

  test('compact resolves undefined and POSTs an empty body', async () => {
    mock.reply(200, { ok: true });
    const res = await client.compact();
    assert.equal(res, undefined);
    const r = mock.last();
    assert.equal(r.method, 'POST');
    assert.equal(r.url, '/v1/admin/compact');
    assert.equal(r.body.length, 0);
  });

  test('flush server error rejects with CadiError 500', async () => {
    mock.reply(500, { error: 'internal error: x' });
    await assert.rejects(async () => client.flush(), cadiError(500, 'internal error: x'));
  });

  test('setBloom(true) returns the server state', async () => {
    mock.reply(200, { bloom_enabled: true });
    const res = await client.setBloom(true);
    assert.deepEqual(res, { bloom_enabled: true });
    const r = mock.last();
    assert.equal(r.method, 'POST');
    assert.equal(r.url, '/v1/admin/bloom?enabled=true');
  });

  test('setBloom(false) sends enabled=false', async () => {
    mock.reply(200, { bloom_enabled: false });
    const res = await client.setBloom(false);
    assert.deepEqual(res, { bloom_enabled: false });
    assert.equal(mock.last().url, '/v1/admin/bloom?enabled=false');
  });
});

describe('timeouts', () => {
  test('flush and compact use at least 300000ms, so a short timeoutMs does not abort them', async () => {
    const short = new CadiClient({ baseUrl: mock.url, timeoutMs: 50 });
    mock.reply(200, { ok: true }, { delayMs: 300 });
    await short.flush();
    mock.reply(200, { ok: true }, { delayMs: 300 });
    await short.compact();
    assert.equal(mock.requests.length, 2);
  });

  test('non-admin requests honour timeoutMs and reject with ETIMEOUT', async () => {
    const short = new CadiClient({ baseUrl: mock.url, timeoutMs: 50 });
    mock.reply(200, {}, { delayMs: 1000 });
    await assert.rejects(async () => short.stats(), (err) => {
      assert.ok(err instanceof CadiError);
      assert.equal(err.code, 'ETIMEOUT');
      assert.equal(err.status, 0);
      assert.equal(err.message, 'request timed out after 50ms');
      return true;
    });
  });

  test('timeoutMs 0 disables the abort signal for flush', async () => {
    let captured;
    const fakeFetch = async (url, init) => {
      captured = { url: String(url), init };
      return new Response('{"ok":true}', { status: 200, headers: { 'content-type': 'application/json' } });
    };
    const noTimeout = new CadiClient({ baseUrl: 'http://fake.invalid', timeoutMs: 0, fetch: fakeFetch });
    const res = await noTimeout.flush();
    assert.equal(res, undefined);
    assert.ok(captured.url.endsWith('/v1/admin/flush'));
    assert.equal(captured.init.signal, undefined);
  });
});

describe('purge', () => {
  const receipt = {
    keys: 2,
    versions_removed: 3,
    tables_checked: 4,
    tables_ruled_out: 3,
    rewritten: [{ old_num: 5, new_num: null, tier: 0, old_bytes: 100, new_bytes: 0 }],
    files_removed: ['000005.sst'],
    bytes_read: 100,
    bytes_written: 0,
    live_bytes: 900,
    elapsed_micros: 42,
  };

  test('an array of keys is POSTed as JSON and the receipt is returned as is', async () => {
    mock.reply(200, receipt);
    const res = await client.purge(['user/1', 'user/2']);
    assert.deepEqual(res, receipt);
    const r = mock.last();
    assert.equal(r.method, 'POST');
    assert.equal(r.url, '/v1/purge');
    assert.equal(r.headers['content-type'], 'application/json');
    assert.deepEqual(r.json(), { keys: ['user/1', 'user/2'], encoding: 'utf8' });
  });

  test('a single key is sent as a one element array', async () => {
    mock.reply(200, receipt);
    await client.purge('user/1');
    assert.deepEqual(mock.last().json().keys, ['user/1']);
  });

  test('rejects non-string keys without sending a request', async () => {
    await assert.rejects(async () => client.purge([1]), TypeError);
    await assert.rejects(async () => client.purge(undefined), TypeError);
    assert.equal(mock.requests.length, 0);
  });

  test('sends the bearer token', async () => {
    const authed = new CadiClient({ baseUrl: mock.url, token: 'tok' });
    mock.reply(200, receipt);
    await authed.purge('k');
    assert.equal(mock.last().headers['authorization'], 'Bearer tok');
  });

  test('server errors reject with CadiError', async () => {
    mock.reply(400, { error: 'invalid parameter: keys' });
    await assert.rejects(async () => client.purge([]), cadiError(400, 'invalid parameter: keys'));
    mock.reply(503, { error: 'database closed' });
    await assert.rejects(async () => client.purge('a'), cadiError(503, 'database closed'));
  });

  test('uses the admin timeout, not the short default', async () => {
    const quick = new CadiClient({ baseUrl: mock.url, timeoutMs: 50 });
    mock.reply(200, receipt, { delayMs: 200 });
    assert.deepEqual(await quick.purge('a'), receipt);
  });
});
