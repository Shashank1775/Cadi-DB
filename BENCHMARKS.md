# CadiCont benchmarks

All numbers come from `tools/cadibench`, built in Release mode (`-O2`). The raw JSON reports
(`-json`) are in [`benchmarks/`](benchmarks/), next to this file.

## Machine and setup

| Item | Value |
|---|---|
| Machine | Apple M3 (Mac15,12; 8 cores: 4 performance + 4 efficiency), 16 GiB RAM, internal SSD (APFS) |
| OS | macOS 14.5 (Darwin 23.5.0), darwin/arm64 |
| Compiler | Apple clang 16.0.0, C++20, `-O2 -DNDEBUG` |
| Date | 2026-12-09 |
| Data dir | a fresh directory under `$TMPDIR` on the internal APFS volume, deleted after each run |
| Workload defaults | `n=200000`, `c=8` threads, 100-byte random values, keys `key%016d`, seed 1 |

**fsync on macOS.** The engine syncs with `fcntl(F_FULLFSYNC)` on macOS, not plain `fsync(2)`.
`F_FULLFSYNC` makes the drive flush its own write cache to stable media, which is the only way to get
real durability on Apple hardware. It costs about **4 to 7 ms per call** on this machine. Linux
`fsync` on a typical NVMe SSD costs much less (often tens to hundreds of µs), so `sync=always`
numbers on Linux servers should be far higher than the ones below. The `interval` and `never`
numbers do not depend on fsync latency.

Latencies are per operation in microseconds, measured with `std::chrono::steady_clock`; percentiles
use nearest rank. Throughput is operations per wall-clock second of each phase. Every run below
finished with **0 errors**.

## Headline numbers

Default command `build/cadibench all` (`sync=interval`, the cadibench default). The table shows the
median of five back-to-back runs (by engine write throughput), which is the run saved as
`benchmarks/all-sync-interval.json`:

| Metric | Result |
|---|---|
| Engine writes (embedded `Put`, 8 threads) | **373,985 ops/s**, p99 **54.2 µs** |
| Engine reads (embedded `Get`, 8 threads) | **1,322,309 ops/s**, p99 **37.2 µs** |
| HTTP writes (`PUT /v1/kv/{key}`, in-process server, keep-alive) | **155,343 ops/s**, p99 **167.4 µs** |
| HTTP reads (`GET /v1/kv/{key}`) | **212,094 ops/s**, p99 **48.1 µs** |
| Bloom speedup, negative lookups (key absent, 16 overlapping tables) | **22.9x** (104,877 to 2,402,152 ops/s) |
| Bloom speedup, positive lookups (key present in 1 of 16 tables) | **7.3x** (193,914 to 1,418,550 ops/s) |
| Bloom false-positive rate (10 bits/key, k=7) | **0.82%** (13,041 of 1,599,544 checks; the theoretical rate is about 0.82%) |
| Durable writes (`sync=always`, F_FULLFSYNC) | 1,791 ops/s at c=8, 10,613 at c=64, **36,595 at c=256** (group commit) |

Spread over the five runs:

| Metric | Min | Max |
|---|---|---|
| Engine writes | 352,203 | 375,645 |
| Engine reads | 1,301,022 | 1,328,383 |
| HTTP writes | 151,082 | 155,343 |
| HTTP reads | 201,132 | 212,094 |
| Bloom speedup, negative | 21.96x | 26.03x |
| Bloom speedup, positive | 6.98x | 7.32x |

The negative "bloom on" number varies the most because each of those lookups takes well under a
microsecond, so scheduling noise dominates.

## 1. Full run: `cadibench all` (sync=interval)

```
build/cadibench all -json benchmarks/all-sync-interval.json
```

Raw JSON: [`benchmarks/all-sync-interval.json`](benchmarks/all-sync-interval.json)

```
# cadibench all (n=200000, c=8, value=100B, sync=interval, quick=false, compiler=clang 16.0.0, darwin/arm64, cpus=8)
```

### engine

| phase | ops | seconds | ops/s | p50 µs | p95 µs | p99 µs | max µs | errors |
|---|---|---|---|---|---|---|---|---|
| write | 200000 | 0.535 | 373985 | 15.4 | 35.1 | 54.2 | 3331.1 | 0 |
| read | 200000 | 0.151 | 1322309 | 3.3 | 20.9 | 37.2 | 304.8 | 0 |

Writes are bounded by the group-commit handoff, not by the WAL or the memtable: with one thread the
same workload with `-sync never` does about 480k Puts/s with a p50 of 1.4 µs, and adding threads
mostly adds queueing.
Each group costs one `write(2)` for the WAL plus waking the waiting threads, and on macOS every
wakeup is a kernel call. Reads take no lock on the memtable path and scale with cores.

### http (in-process)

`ops = n/4 = 50000`. The real `HttpServer` on `127.0.0.1:0` and 8 client threads, each with one
keep-alive connection, all in one process.

| phase | ops | seconds | ops/s | p50 µs | p95 µs | p99 µs | max µs | errors |
|---|---|---|---|---|---|---|---|---|
| write | 50000 | 0.322 | 155343 | 41.1 | 100.7 | 167.4 | 3295.7 | 0 |
| read | 50000 | 0.236 | 212094 | 37.4 | 43.5 | 48.1 | 69.7 | 0 |

### bloom (keys=200000, tables=16, lookups=100000)

The 200,000 even-numbered keys are written in random order into 16 flushes, which gives 16
overlapping tier-0 SSTables with auto-compaction off. Each table spans the whole key range, so the
range check never rules a table out. Negative lookups use odd-numbered keys, which fall inside every
table's range, so only the bloom filter can skip a table.

| lookup | bloom | ops/s | p50 µs | p99 µs | block reads/lookup | bloom checks | bloom negatives | false positives | errors |
|---|---|---|---|---|---|---|---|---|---|
| negative | off | 104877 | 71.9 | 125.0 | 15.995 | 0 | 0 | 0 | 0 |
| negative | on | 2402152 | 0.6 | 35.6 | 0.130 | 1599544 | 1586503 | 13041 | 0 |
| positive | off | 193914 | 37.5 | 97.1 | 8.511 | 0 | 0 | 0 | 0 |
| positive | on | 1418550 | 3.3 | 33.9 | 1.062 | 851054 | 744898 | 6156 | 0 |

| lookup | speedup (on vs off) |
|---|---|
| negative | 22.90x |
| positive | 7.32x |

How to read this table:

- **Negative, bloom off.** Every lookup reads one data block from each of the 16 tables (15.995
  block reads per lookup) and finds nothing.
- **Negative, bloom on.** 99.2% of table probes are rejected by the filter. Only false positives
  reach the disk: 0.130 block reads per lookup. With no I/O left, a lookup is 16 filter probes
  (a hash and 7 bit tests each), which is why the speedup is so large.
- **Positive, bloom off.** Tables are searched newest-first until the key is found, which takes
  about 8.5 block reads per lookup (half of 16, on average).
- **Positive, bloom on.** About 1.06 block reads per lookup: the one table that has the key, plus a
  rare false positive.
- **No block cache.** There is no block cache, so every block read is a `pread` plus a CRC check.
  The OS page cache keeps the files in RAM in this benchmark, so these numbers measure syscall and
  CRC cost, not disk seeks. On a cold cache or a real disk the speedup would be larger.

## 2. Sync-mode variants

CadiCont has three WAL sync modes (`always`, `interval`, `never`). The server binary defaults to
`always`, while cadibench defaults to `interval`, so the engine and http workloads were also run
with the other two modes.

```
build/cadibench engine -sync always -json benchmarks/engine-sync-always.json
build/cadibench http   -sync always -json benchmarks/http-sync-always.json
build/cadibench engine -sync never  -json benchmarks/engine-sync-never.json
build/cadibench http   -sync never  -json benchmarks/http-sync-never.json
```

### Engine (n=200000, c=8)

| sync | phase | ops/s | p50 µs | p95 µs | p99 µs | max µs | errors |
|---|---|---|---|---|---|---|---|
| always | write | 1791 | 4714.6 | 6531.5 | 7731.3 | 23341.8 | 0 |
| always | read | 1206960 | 3.7 | 21.0 | 41.9 | 2476.5 | 0 |
| interval | write | 373985 | 15.4 | 35.1 | 54.2 | 3331.1 | 0 |
| interval | read | 1322309 | 3.3 | 20.9 | 37.2 | 304.8 | 0 |
| never | write | 422137 | 15.2 | 34.0 | 50.4 | 3171.2 | 0 |
| never | read | 1313859 | 3.4 | 20.7 | 37.0 | 220.9 | 0 |

### HTTP in-process (ops=50000, c=8)

| sync | phase | ops/s | p50 µs | p95 µs | p99 µs | max µs | errors |
|---|---|---|---|---|---|---|---|
| always | write | 1538 | 5101.7 | 6466.2 | 7114.6 | 14998.5 | 0 |
| always | read | 182420 | 38.3 | 88.5 | 130.1 | 1039.0 | 0 |
| interval | write | 155343 | 41.1 | 100.7 | 167.4 | 3295.7 | 0 |
| interval | read | 212094 | 37.4 | 43.5 | 48.1 | 69.7 | 0 |
| never | write | 162404 | 41.7 | 95.1 | 146.0 | 2888.5 | 0 |
| never | read | 210370 | 37.6 | 44.0 | 49.5 | 74.2 | 0 |

### Group commit under `sync=always`

With `sync=always`, every acknowledged write is on stable media. The writer at the head of the queue
batches all requests that are waiting (up to 1024 requests or 4 MiB) into one WAL append and one
`F_FULLFSYNC`. Throughput therefore grows with the number of concurrent writers, while latency stays
close to one fsync:

```
build/cadibench engine -sync always -c 64  -n 100000 -json benchmarks/engine-sync-always-c64.json
build/cadibench engine -sync always -c 256 -n 100000 -json benchmarks/engine-sync-always-c256.json
```

| concurrency | write ops/s | p50 µs | p99 µs | writes per fsync (approx.) |
|---|---|---|---|---|
| 8 | 1791 | 4714.6 | 7731.3 | about 8 |
| 64 | 10613 | 6010.8 | 9013.8 | about 60 |
| 256 | 36595 | 6934.0 | 10265.4 | about 250 |

At c=64 and c=256 the read phase has a much higher p99 (0.9 ms and 4.0 ms). That comes from running
64 or 256 threads on 8 cores (scheduler queueing), not from the engine; read throughput stays
around 1.4M ops/s.

### Takeaways

- `interval` (default fsync every 100 ms) costs about 11% of write throughput compared with
  `never`, and loses at most about 100 ms of acknowledged writes if the machine crashes. A process
  crash loses nothing, because data is already in the OS page cache.
- `always` is limited by F_FULLFSYNC latency on macOS. Use many concurrent writers or `POST
  /v1/batch` to amortize each fsync. On Linux, expect much higher numbers.
- The sync mode does not affect reads.
- Over HTTP, a request takes about 40 µs end to end (p50), and that dominates the engine cost. For
  bulk loads use `/v1/batch`, or embed the C++ library directly.

## Reproducing

```sh
make bench                 # = bin/cadibench all -json bench.json
make bench-quick           # smoke run, a few seconds
bin/cadibench http -url http://localhost:7070 -token "$CADICONT_TOKEN"   # against a running server
```

`bench.json` and `bench-quick.json` written to the project root are gitignored. Copy a report into
`benchmarks/` to keep it.
