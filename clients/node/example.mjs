// example.mjs - runnable demo of the cadicont Node client against a live CadiCont server.
//
// Run it directly:
//   node example.mjs
//   CADICONT_URL=http://localhost:7070 CADICONT_TOKEN=secret node example.mjs
//
// CADICONT_URL defaults to http://localhost:7070. CADICONT_TOKEN is optional and is sent as a
// Bearer token. The demo writes under the 'example/' prefix and deletes those keys at the end.
// It is not part of the test suite: node --test does not match this file, and it does nothing
// unless you run it.

import { CadiClient, CadiError } from './index.mjs';

const client = new CadiClient({
  baseUrl: process.env.CADICONT_URL || 'http://localhost:7070',
  token: process.env.CADICONT_TOKEN || undefined,
});

const KEYS = {
  text: 'example/text',
  json: 'example/json',
  bin: 'example/bin',
  batch1: 'example/batch/1',
  batch2: 'example/batch/2',
  batch3: 'example/batch/3',
  batchOld: 'example/batch/0',
};

async function main() {
  const health = await client.health();
  console.log(`server status=${health.status} version=${health.version}`);

  await client.put(KEYS.text, 'hello cadicont');
  await client.put(KEYS.json, { name: 'demo', tags: ['a', 'b'] });
  await client.put(KEYS.bin, Buffer.from([0, 1, 2, 255]));

  console.log('get        ->', await client.get(KEYS.text));
  console.log('getJSON    ->', await client.getJSON(KEYS.json));
  console.log('getBuffer  ->', await client.getBuffer(KEYS.bin));
  console.log('has(text)  ->', await client.has(KEYS.text));
  console.log('has(miss)  ->', await client.has('example/missing'));

  await client.put(KEYS.batchOld, 'to be deleted');
  const result = await client.batch([
    { op: 'put', key: KEYS.batch1, value: 'one' },
    { op: 'put', key: KEYS.batch2, value: { two: 2 } },
    { op: 'put', key: KEYS.batch3, value: 3 },
    { op: 'delete', key: KEYS.batchOld },
  ]);
  console.log(`batch applied ${result.applied} operations`);

  console.log('keys under example/ (pages of 2):');
  for await (const item of client.scanAll({ prefix: 'example/', limit: 2 })) {
    console.log(`  ${item.key}`);
  }

  const stats = await client.stats();
  console.log(`stats: puts=${stats.puts} gets=${stats.gets} tables=${stats.tables}`);

  // Clean up everything the demo wrote.
  await client.batch(
    Object.values(KEYS).map((key) => ({ op: 'delete', key })),
  );
  console.log('cleaned up example/ keys');
}

main().catch((err) => {
  console.error(err instanceof CadiError ? `CadiError ${err.status} ${err.code ?? ''}: ${err.message}` : err);
  process.exitCode = 1;
});
