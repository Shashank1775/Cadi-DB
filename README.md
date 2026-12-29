# Cadi DB

Cadi DB is a small key-value database written in C++20. It is an LSM tree, the same basic design
as LevelDB and RocksDB. I built it after interning at Cadi, a company that resells overstock,
because inventory data is mostly writes. Besides the standard library it only uses Boost.

**[Try the live demo](https://cadi-db.vercel.app).** It runs the real engine in your browser
through WebAssembly, including a crash simulator.

The binary, environment variables, Node package and file format still use the older name,
`cadicont`.

## Purge: deleting something for real

In an LSM tree, `Delete` only hides a key. The old value stays in the files until a compaction
happens to reach it, and that may be never. `Purge` rewrites just the files that hold the key and
returns a receipt once the old files are gone.

On a 1 GiB database, purging one key wrote 32 MiB and took 51 to 95 ms over five runs. Delete plus
a full compaction wrote 1,007 MiB and took 1 to 1.8 s ([details](BENCHMARKS.md#3-purge-removing-keys-for-good)).

This is a real receipt. The server held 2,000 users, and `user/42` had been written twice:

```sh
curl -X POST localhost:7070/v1/purge -d '{"keys":["user/42"]}'
```

```json
{"keys":1, "versions_removed":3, "tables_checked":3, "tables_ruled_out":0,
 "rewritten":[
   {"old_num":7, "new_num":null, "tier":0, "old_bytes":98,     "new_bytes":0},
   {"old_num":5, "new_num":8,    "tier":0, "old_bytes":2264,   "new_bytes":2046},
   {"old_num":3, "new_num":9,    "tier":0, "old_bytes":444301, "new_bytes":444083}],
 "files_removed":["000004.log","000007.sst","000005.sst","000003.sst"],
 "bytes_read":446663, "bytes_written":446129, "live_bytes":446663, "elapsed_micros":27713}
```

The three versions are two values and one delete marker. [docs/PURGE.md](docs/PURGE.md) explains
how it works and what it does not cover.

## Running it

You need a C++20 compiler (Clang 16+ or GCC 13+), CMake 3.20+ and Boost 1.86+.
On macOS: `brew install boost cmake ninja`. On Ubuntu 26.04:
`apt install g++ cmake ninja-build libboost-all-dev`. Older releases ship an older Boost; the
[Dockerfile](Dockerfile) shows the packages for Debian 13.

```sh
make build                                  # bin/cadicont and bin/cadibench
./bin/cadicont -data ./data                 # listens on :7070
curl -X PUT --data-binary 'hello' localhost:7070/v1/kv/greeting
curl localhost:7070/v1/kv/greeting          # hello
```

There is also a Docker setup: `docker compose up -d --build`.

| Flag | Env var | Default | What it does |
|---|---|---|---|
| `-addr` | `CADICONT_ADDR` | `:7070` | where to listen |
| `-data` | `CADICONT_DATA` | `./data` | data directory |
| `-token` | `CADICONT_TOKEN` | none | require `Authorization: Bearer <token>` |
| `-sync` | `CADICONT_SYNC` | `always` | `always`, `interval` or `never` |
| `-sync-interval` | `CADICONT_SYNC_INTERVAL` | `100ms` | fsync period for `interval` |
| `-memtable-mb` | `CADICONT_MEMTABLE_MB` | `4` | memtable size before flushing |
| `-bloom-bits` | `CADICONT_BLOOM_BITS` | `10` | Bloom filter bits per key, `0` turns filters off |
| `-fanout` | `CADICONT_FANOUT` | `4` | files per tier before compaction |
| `-max-body-mb` | `CADICONT_MAX_BODY_MB` | `16` | largest request body |

`-healthcheck` probes a running server and `-version` prints the version.

With `always`, a write is fsynced before it is acknowledged, so a power cut loses nothing.
`interval` can lose about the last 100 ms if the power goes. `never` leaves it to the OS. A
process crash alone loses nothing in any mode.

## How it works

```
  write ──► WAL (append + fsync) ──► memtable (sorted, in memory)
                                         │ full at 4 MiB
                                         ▼
     tier 0:  [sst] [sst] [sst] [sst]  ──┐ 4 in a tier get merged
     tier 1:  [sst] [sst]  ◄─────────────┘ into the next tier, in files of about 32 MiB
     tier 2:  [sst]

  read ──► memtable ──► newest SSTable ──► ... ──► oldest SSTable
                        (a Bloom filter skips files that cannot have the key)
```

A write goes to the log first and then to the memtable. Writers that are waiting share one fsync.
A full memtable is written out as a sorted file, and background compaction merges those files and
drops overwritten and deleted keys. Because merged output is split into files of about 32 MiB,
Purge never has to rewrite much for one key. On startup the engine reads the list of live files
and replays the log. The file formats are in [docs/FORMAT.md](docs/FORMAT.md).

## HTTP API

If the server has a token, send `Authorization: Bearer <token>` on everything except `/health`.

| Route | What it does |
|---|---|
| `GET /v1/kv/{key}` | get a value (raw bytes), `404` if missing |
| `PUT /v1/kv/{key}` | set a value (the body is the value) |
| `DELETE /v1/kv/{key}` | delete a key |
| `POST /v1/purge` | `{"keys":["a","b"]}`, remove keys from every file, returns a receipt |
| `POST /v1/mget` | `{"keys":["a","b"]}` returns `{"values":["1",null]}` |
| `POST /v1/batch` | `{"ops":[{"op":"put","key":"a","value":"1"},{"op":"delete","key":"b"}]}`, atomic |
| `GET /v1/scan` | `?prefix=user/&limit=100`, pass `next` back as `start` for the next page |
| `GET /v1/stats` | engine counters |
| `POST /v1/admin/flush` | write the memtable to disk |
| `POST /v1/admin/compact` | merge everything |
| `GET /health` | `{"status":"ok"}` |

Encode keys in URLs (`users/42` is `/v1/kv/users%2F42`), or use `/v1/kv?key=...`. JSON bodies hold
UTF-8 strings; add `"encoding":"base64"` for binary data. Keys can be up to 16 KiB, values up to
64 MiB, and one purge takes up to 10,000 keys.

## Node.js

There is a client with no dependencies in [`clients/node`](clients/node/) (Node 18+, with
TypeScript types). Install it with `npm install /path/to/Cadi-DB/clients/node`.

```js
import { CadiClient } from 'cadicont';        // an .mjs file

const db = new CadiClient({ baseUrl: 'http://localhost:7070' });

await db.put('user/7', { name: 'Ada' });
const receipt = await db.purge(['user/7', 'user/8']);
console.log(receipt.versions_removed, receipt.files_removed);
await db.get('user/7');                       // null
```

## C++

You can skip HTTP and link the engine into your program. Add it with `add_subdirectory` (with
`-DCADICONT_TESTS=OFF`) and link `lsm`.

```cpp
#include "lsm/db.h"

lsm::Options opts;
opts.sync_mode = lsm::SyncMode::kInterval;
std::unique_ptr<lsm::DB> db;
lsm::Status s = lsm::DB::Open("./data", opts, &db);
if (!s.ok()) { /* s.ToString() says why */ }

db->Put("user/1", R"({"name":"Ada"})");

std::string v;
s = db->Get("user/1", &v);

lsm::PurgeReceipt receipt;
s = db->Purge({"user/1"}, &receipt);          // OK means no file holds it any more

db->Close();
```

There are also `Delete`, `Write` for atomic batches, `Scan`, `Flush` and `Compact`
(see [`lsm/db.h`](lsm/db.h)). All of them are safe to call from several threads.

## Speed

On my MacBook (M3), 8 concurrent clients, 100-byte values, `sync=interval`:

| | Throughput | p99 latency |
|---|---|---|
| Writes, embedded | 303k/s | 61 µs |
| Reads, embedded | 1.30M/s | 28 µs |
| Writes over HTTP | 97k/s | 156 µs |
| Reads over HTTP | 111k/s | 114 µs |

Bloom filters make lookups of missing keys 22 times faster with 16 overlapping files, and lookups
of existing keys 8 times faster. With `sync=always` and 256 writers it does about 40k writes/s.
[BENCHMARKS.md](BENCHMARKS.md) has the method and full results. To run them yourself, use
`make bench-quick` or `./bin/cadibench all`, and `./bin/cadibench purge` for the purge numbers.

## Testing

```sh
make test        # all C++ tests
make asan        # the same with AddressSanitizer and UBSan
make tsan        # ThreadSanitizer
make node-test   # Node client
```

The part I care most about is the crash simulator in [`sim/`](sim/). It records every file
operation during a purge, then works out what a power cut after each one would leave on disk. The
real engine opens each result, and the test checks that the key is either untouched or completely
gone. `sim_test` checks 3,720 such crash states, including crashes during recovery.

## Limits

- A purge does not reach backups, snapshots, blocks an SSD has not yet erased, or process memory.
  See [docs/PURGE.md](docs/PURGE.md).
- One node only. No replication.
- No block cache or compression.
- Size-tiered compaction only.
- No transactions across requests, snapshots or compare-and-swap.
- No TLS and only one shared token. Put a proxy in front of it if it faces the internet.
- Linux and macOS only.

## The website

The site runs the engine compiled with Emscripten. You need Node 22+, Emscripten and the Boost
headers.

```sh
cd site
npm ci
npm run build:wasm
npm run dev
```

## Project layout

```
lsm/              the storage engine
server/           HTTP handler and socket server
sim/              crash simulator
wasm/             browser bindings and build script
site/             the demo website
tools/cadicont/   the server binary
tools/cadibench/  benchmarks
tools/common/     flag parsing and a small HTTP client
tests/            Boost.Test suites
clients/node/     Node.js client
docs/             design of Purge and the file formats
```
