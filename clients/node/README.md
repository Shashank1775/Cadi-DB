# cadicont (Node.js client)

Zero-dependency Node.js client for the CadiCont key-value database HTTP API.

## Install

From the repository, install the local package:

```sh
npm install ./clients/node
```

Or copy the `clients/node` directory into your project.

The package has no dependencies. It needs Node.js 18 or newer (it uses the global `fetch`).

## Quick start

CommonJS:

```js
const { CadiClient } = require('cadicont');

const client = new CadiClient({ baseUrl: 'http://localhost:7070' });
await client.put('greeting', 'hello');
console.log(await client.get('greeting')); // 'hello'
```

ESM:

```js
import { CadiClient, CadiError } from 'cadicont';

const client = new CadiClient();
await client.put('user/1', { name: 'Ada' });
console.log(await client.getJSON('user/1')); // { name: 'Ada' }
```

The default export is also available: `import CadiClient from 'cadicont';`

## Options

`new CadiClient(options)`

| Option | Default | Description |
|---|---|---|
| `baseUrl` | `http://localhost:7070` | Server URL. Trailing slashes are removed. |
| `token` | none | If set, every request sends `Authorization: Bearer <token>`, including `health()`. |
| `timeoutMs` | `10000` | Per-request timeout in milliseconds. `0` disables the timeout. |
| `fetch` | `globalThis.fetch` | Replacement `fetch` implementation, mainly for tests. |

## API

| Method | Behaviour |
|---|---|
| `get(key)` | Returns the value decoded as UTF-8, or `null` if the key does not exist (404). |
| `getBuffer(key)` | Returns the raw value as a `Buffer`, or `null` on 404. |
| `getJSON(key)` | Returns `JSON.parse` of the UTF-8 value, or `null` on 404. Invalid JSON rejects with the `SyntaxError`. |
| `put(key, value)` | Stores a value. A string is stored as UTF-8. A `Buffer` or `Uint8Array` is stored as raw bytes. Any other value (object, array, number, boolean, `null`) is stored as `JSON.stringify(value)`. `undefined` throws a `TypeError`. |
| `delete(key)` | Deletes a key. Resolves even if the key did not exist. |
| `has(key)` | Sends a `HEAD` request. Resolves `true` for 200 and `false` for 404. |
| `mget(keys)` | Fetches many keys in one request. Returns an array in the same order as `keys`, with `null` for missing keys. Values are UTF-8 strings. Throws a `TypeError` if `keys` is not an array of strings. |
| `mgetBuffer(keys)` | Like `mget`, but returns `Buffer`s (or `null`). Use it for binary values. |
| `batch(ops)` | Applies `{ op: 'put', key, value }` and `{ op: 'delete', key }` operations atomically. Resolves `{ applied }`, the number of operations. If any `put` value is a `Buffer` or `Uint8Array`, the whole batch is sent base64-encoded. Otherwise values are converted as in `put`. Delete operations ignore any `value`. |
| `scan(options)` | Returns one page as `{ items, next }`. Options: `prefix`, `start` (inclusive), `end` (exclusive), `limit` (server default 100, maximum 10000), `keysOnly`. `items` holds `{ key, value }` (only `key` when `keysOnly`). `next` is the key to pass as `start` for the next page, or `null` when there are no more pages. |
| `scanAll(options)` | Async iterator over every matching item. It requests pages of `limit` items (default 1000) and follows `next` automatically. |
| `purge(keyOrKeys)` | Deletes one key or an array of keys and removes every copy of them, and of every value they ever had, from the server's files. It resolves only after the old files are deleted. The result is the purge receipt with the server's field names (`keys`, `versions_removed`, `tables_checked`, `tables_ruled_out`, `rewritten`, `files_removed`, `bytes_read`, `bytes_written`, `live_bytes`, `elapsed_micros`). The receipt never contains the keys. At most 10000 keys per call. Uses the same long timeout as `flush()`. |
| `stats()` | Returns the engine statistics object (`puts`, `gets`, `tables`, `bloom_enabled`, and so on). |
| `health()` | Returns `{ status, version }`. |
| `flush()` | Flushes the memtable to disk. Resolves `undefined`. Uses a timeout of at least 300 seconds, unless `timeoutMs` is `0`. |
| `compact()` | Runs compaction. Resolves `undefined`. Uses a timeout of at least 300 seconds, unless `timeoutMs` is `0`. |
| `setBloom(enabled)` | Turns Bloom filters on or off. Resolves `{ bloom_enabled }` with the state after the call. |

Batch example:

```js
await client.batch([
  { op: 'put', key: 'a', value: '1' },
  { op: 'put', key: 'b', value: { x: 1 } },
  { op: 'delete', key: 'old' },
]);
```

Iterating all keys under a prefix:

```js
for await (const item of client.scanAll({ prefix: 'user/', limit: 500 })) {
  console.log(item.key, item.value);
}
```

Purging keys for good, for example to answer an erasure request:

```js
const receipt = await client.purge(['user/1', 'user/1/sessions']);
console.log(receipt.versions_removed, receipt.files_removed);
```

`delete` only hides a key from reads. `purge` rewrites the files that hold it. See `docs/PURGE.md` for what it covers.

To list only keys, pass `keysOnly: true`. Items then have no `value`.

## Errors

Failed requests reject with a `CadiError`. Its fields are:

- `status`: the HTTP status code, or `0` for network errors and timeouts.
- `code`: `'ETIMEOUT'` when the request timed out, `'ENETWORK'` when `fetch` failed, or `undefined` for HTTP errors.
- `body`: the raw response body text, when there is one.
- `message`: the server's `error` field when present, otherwise `HTTP <status>`.

`get`, `getBuffer`, `getJSON` and `has` return `null` or `false` for a 404 instead of throwing.

```js
const { CadiClient, CadiError } = require('cadicont');

try {
  await client.put('k', 'v');
} catch (err) {
  if (err instanceof CadiError && err.code === 'ETIMEOUT') {
    console.error('server did not answer in time');
  } else if (err instanceof CadiError) {
    console.error(`server error ${err.status}: ${err.message}`);
  } else {
    throw err;
  }
}
```

## Key encoding

Keys are sent in the URL path, percent-encoded, so `/` is allowed in keys (`user/1` is stored under `user/1`). The keys `.` and `..` cannot appear as path segments, so the client sends them as a query parameter (`?key=`) instead. Keys must be strings. The client does not check for empty keys; the server rejects them.

## Binary data

Store bytes with a `Buffer` or `Uint8Array` value. Read them back with `getBuffer` or `mgetBuffer`, not `get`, because `get` decodes UTF-8 and would corrupt arbitrary bytes.

```js
await client.put('blob', Buffer.from([0, 1, 2, 255]));
const bytes = await client.getBuffer('blob'); // Buffer <00 01 02 ff>
```

## TypeScript

The package ships `index.d.ts`, which is referenced from `package.json`. No `@types` package is needed.

## Testing

From the package directory:

```sh
npm test
```

`npm test` runs `node --test`. The mock-server tests need no running server. To also run the integration tests against a live server, set `CADICONT_URL` (and `CADICONT_TOKEN` if the server requires a token):

```sh
CADICONT_URL=http://localhost:7070 CADICONT_TOKEN=secret npm test
```

To run the example against a live server:

```sh
node example.mjs
```
