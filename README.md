# CadiCont

CadiCont is a little key-value database I built to sit behind my other projects. It's an
LSM tree, the same basic design RocksDB, LevelDB and Bigtable use, written in C++20. Besides the
standard library it only uses Boost (JSON parsing, HTTP message parsing, and the test framework).

You can run it as a tiny HTTP server and talk to it from Node (or anything that speaks HTTP), or
link the engine library straight into a C++ app. It builds with CMake on Linux and macOS.

```sh
make build && ./bin/cadicont               # listening on :7070, data in ./data
curl -X PUT --data-binary 'hello' localhost:7070/v1/kv/greeting
curl localhost:7070/v1/kv/greeting         # hello
```

## How fast is it?

Measured on my MacBook (Apple M3), 8 concurrent clients, 100-byte values:

| | Throughput | p99 latency |
|---|---|---|
| Writes (embedded C++) | **~374k/s** | 54 µs |
| Reads (embedded C++) | **~1.32M/s** | 37 µs |
| Writes over HTTP | **~155k/s** | 167 µs |
| Reads over HTTP | **~212k/s** | 48 µs |

**Bloom filters make lookups much faster.** With data spread across 16 overlapping files on
disk, looking up a key that doesn't exist goes from reading ~16 blocks to ~0.13 blocks, which is
**about 23x faster**. Lookups for keys that do exist get **about 7x faster**. The filters'
false-positive rate came out at 0.82%, right where the theory says it should be for 10 bits per key.

These numbers use `sync=interval` (fsync every 100 ms). With `sync=always`, every write waits for
the disk, and on macOS that costs ~4-7 ms per fsync. It still reaches about 37k writes/s with 256
concurrent writers, because they all share each fsync. Full results are in
[BENCHMARKS.md](BENCHMARKS.md).

## How it works

```
  write ──► WAL (append + fsync) ──► memtable (sorted, in memory)
                                         │ full at 4 MiB
                                         ▼
                                   flush to an SSTable (sorted file on disk)
                                         │
                                         ▼
     tier 0:  [sst] [sst] [sst] [sst]  ──┐ 4 files in a tier get merged
     tier 1:  [sst] [sst]  ◄─────────────┘ into one file in the next tier
     tier 2:  [sst]

  read ──► memtable ──► newest SSTable ──► ... ──► oldest SSTable
                        (a Bloom filter says "definitely not here" and skips the file)
```

- **Writes** go into a write-ahead log first, so nothing acknowledged is lost if the process dies.
  Then they land in an in-memory skiplist. The writer at the head of the queue batches all the
  writes that are waiting into one log append and one fsync ("group commit"). That's why throughput
  goes up as you add concurrent writers.
- **Flushes.** When the memtable fills up, it's written out as an immutable sorted file (an
  SSTable): 4 KiB data blocks with checksums, a Bloom filter, an index and a footer.
- **Reads** check memory first, then the files from newest to oldest. The first answer found wins,
  and that answer can be "deleted". Each file's Bloom filter lets us skip files that can't have the
  key without touching the disk.
- **Compaction** runs in the background. Once 4 files pile up in a tier, they get merged into one
  bigger file in the next tier, dropping overwritten values and deleted keys along the way.
- **Crash recovery.** On startup it reads the `MANIFEST` (the list of live files), cleans up any
  half-written files, and replays the log. A torn write at the end of the log is detected by its
  checksum and dropped.

If you want the byte-level details, the file formats are written up in
[docs/FORMAT.md](docs/FORMAT.md).

## Running it

You need a C++20 compiler (Clang 16+ or GCC 13+), CMake 3.20+ and Boost 1.83+ (`brew install
boost cmake ninja` on macOS, `apt install g++ cmake ninja-build libboost-all-dev` on Debian/Ubuntu).

```sh
make build                 # bin/cadicont and bin/cadibench (Release build in build/)
./bin/cadicont -data ./data -token my-secret
```

Or call CMake yourself:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

Or with Docker. The image builds on `debian:trixie` and runs on `debian:trixie-slim`:

```sh
docker compose up -d --build
# or
docker build -t cadicont . && docker run -p 7070:7070 -v cadicont-data:/data cadicont
```

> The Docker setup hasn't been tested much yet. Building from source is the well-trodden path.

### Configuration

Every flag can also be set with an environment variable, which is handy for containers.

| Flag | Env var | Default | What it does |
|---|---|---|---|
| `-addr` | `CADICONT_ADDR` | `:7070` | where to listen |
| `-data` | `CADICONT_DATA` | `./data` | data directory |
| `-token` | `CADICONT_TOKEN` | none | require `Authorization: Bearer <token>` (off if empty) |
| `-sync` | `CADICONT_SYNC` | `always` | `always`, `interval` or `never` (see below) |
| `-sync-interval` | `CADICONT_SYNC_INTERVAL` | `100ms` | fsync period for `interval` mode |
| `-memtable-mb` | `CADICONT_MEMTABLE_MB` | `4` | memtable size before flushing |
| `-bloom-bits` | `CADICONT_BLOOM_BITS` | `10` | Bloom filter bits per key (`0` turns filters off) |
| `-fanout` | `CADICONT_FANOUT` | `4` | files per tier before compaction kicks in |
| `-max-body-mb` | `CADICONT_MAX_BODY_MB` | `16` | largest request body accepted |

Two more flags: `-healthcheck` probes a running server (it's what the Docker HEALTHCHECK uses), and
`-version` prints the version. The server shuts down cleanly on Ctrl-C or SIGTERM.

### Picking a sync mode

- **`always`** (the default): a write isn't acknowledged until it's fsynced. Nothing is lost, even
  if the machine loses power. It's the slowest mode, so batch writes or run them concurrently if
  you need throughput.
- **`interval`**: fsync every 100 ms. If the process crashes, nothing is lost. If the machine loses
  power, you can lose up to ~100 ms of writes. This is usually the sweet spot.
- **`never`**: leave it to the OS. It's the fastest mode, and a power cut can lose recent writes.

## Using it from Node.js

There's a zero-dependency client in [`clients/node`](clients/node/). It needs Node 18+ and works
with both `require` and `import`, and it ships TypeScript types.

```sh
npm install /path/to/Cadi-DB/clients/node
```

```js
const { CadiClient } = require('cadicont');   // or: import { CadiClient } from 'cadicont'

const db = new CadiClient({
  baseUrl: 'http://localhost:7070',
  token: process.env.CADICONT_TOKEN,          // only if the server has one
});

await db.put('user/1', { name: 'Ada' });      // objects are stored as JSON
await db.getJSON('user/1');                   // { name: 'Ada' }
await db.get('missing');                      // null

await db.batch([                              // all or nothing
  { op: 'put', key: 'user/2', value: { name: 'Grace' } },
  { op: 'delete', key: 'user/1' },
]);

for await (const { key, value } of db.scanAll({ prefix: 'user/' })) {
  console.log(key, value);
}
```

Other methods: `getBuffer`, `has`, `delete`, `mget`, `scan` (one page at a time), `stats`,
`health`, `flush`, `compact`. Binary values work too: pass a `Buffer` and read it back with
`getBuffer`. Errors are thrown as `CadiError`, with `.status` and `.code`. The full reference is
in [clients/node/README.md](clients/node/README.md).

## HTTP API

If the server has a token, send `Authorization: Bearer <token>` on everything except `/health`.

| Route | What it does |
|---|---|
| `GET /v1/kv/{key}` | get a value (raw bytes), `404` if missing |
| `PUT /v1/kv/{key}` | set a value (request body is the value) |
| `DELETE /v1/kv/{key}` | delete a key |
| `POST /v1/mget` | `{"keys":["a","b"]}` → `{"values":["1",null]}` |
| `POST /v1/batch` | `{"ops":[{"op":"put","key":"a","value":"1"},{"op":"delete","key":"b"}]}`, applied atomically |
| `GET /v1/scan` | `?prefix=user/&limit=100` → `{"items":[...],"next":"..."}`. Pass `next` back as `start` for the next page |
| `GET /v1/stats` | engine counters (files, flushes, compactions, Bloom filter hits) |
| `POST /v1/admin/flush` | force the memtable to disk |
| `POST /v1/admin/compact` | merge everything into one file |
| `GET /health` | `{"status":"ok"}` |

A few things worth knowing:

- **Keys go in the URL**, so encode them with `encodeURIComponent`: `users/42` becomes
  `/v1/kv/users%2F42`. You can also use `/v1/kv?key=...`.
- **Binary data.** JSON bodies use UTF-8 strings by default. Add `"encoding":"base64"` (or
  `?encoding=base64` on scan) for binary keys and values.
- **Limits.** Keys can be up to 16 KiB and values up to 64 MiB.
- **Errors** come back as `{"error":"..."}` with a sensible status code (400, 401, 404, 413, 503).

## Embedding it in C++

If your app is in C++, you can skip HTTP entirely. It's several times faster and there's no extra
process to run. Link the `lsm` CMake target and include `lsm/db.h`:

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
if (s.Is(lsm::Code::kNotFound)) {
  // not there
}

lsm::Batch b;
b.Put("user/2", "...");
b.Delete("user/1");
db->Write(b);  // atomic

lsm::ScanOptions so;
so.prefix = "user/";
so.limit = 100;
lsm::ScanResult page;
db->Scan(so, &page);  // page.items, and page.next while page.has_next

db->Close();
```

Everything on `lsm::DB` is safe to call from multiple threads. To pull it into another CMake
project, `add_subdirectory(/path/to/Cadi-DB)` with `-DCADICONT_TESTS=OFF` and link `lsm`.

Want HTTP inside your own program? Link `cadiserver` and serve a `cadicont::Handler` over a
`cadicont::HttpServer` (see `tools/cadicont/app.cpp`).

## Benchmarking it yourself

```sh
make bench-quick                           # a few seconds
./bin/cadibench all                        # the full run behind the numbers above
./bin/cadibench http -url http://localhost:7070   # against a running server
```

## What it doesn't do (yet)

It's a single-node database, and there are things I deliberately left out:

- **No replication or failover.** To back it up, flush and copy the data directory.
- **No block cache or compression.** It leans on the OS page cache.
- **Size-tiered compaction only.** It's simple and keeps writes cheap, but leveled compaction would
  keep reads and disk usage tighter on big datasets.
- **No transactions across requests.** Batches are atomic, but there are no snapshots or
  compare-and-swap.
- **No TLS, one shared token.** Put it behind Caddy or nginx if it's exposed to the internet.
- **No Windows support.** It's POSIX only (Linux and macOS).

Things I'd like to add: a gRPC API with streaming scans, a block cache, leveled compaction, TTLs,
and Prometheus metrics.

## Project layout

```
lsm/              the storage engine (WAL, memtable, SSTables, Bloom filters, compaction)
server/           HTTP handler and socket server
tools/cadicont/   the server binary
tools/cadibench/  benchmark tool
tools/common/     flag parsing and a small HTTP client for the tools
tests/            Boost.Test suites
clients/node/     Node.js client
docs/             on-disk format
```

```sh
make test        # all C++ tests (ctest)
make asan        # the same tests in a Debug build with AddressSanitizer + UBSan
make node-test   # Node client tests
```
