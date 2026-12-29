# Cadi DB benchmarks

All numbers come from `tools/cadibench`, built in Release mode (`-O2`). The raw JSON reports
(`-json`) are in [`benchmarks/`](benchmarks/), next to this file.

## Machine and setup

| Item | Value |
|---|---|
| Machine | Apple M3 (Mac15,12; 8 cores: 4 performance + 4 efficiency), 16 GiB RAM, internal SSD (APFS) |
| OS | macOS 27.3.1 (Darwin 27.3.0), darwin/arm64 |
| Compiler | Apple clang 16.0.0, C++20, `-O2 -DNDEBUG` |
| Date | 2026-12-28 |
| Data dir | a fresh directory under `$TMPDIR` on the internal APFS volume, deleted after each run |
| Workload defaults | `n=200000`, `c=8` threads, 100-byte random values, keys `key%016d`, seed 1 (`purge` differs, see below) |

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
| Engine writes (embedded `Put`, 8 threads) | **303,435 ops/s**, p99 **61.2 µs** |
| Engine reads (embedded `Get`, 8 threads) | **1,298,765 ops/s**, p99 **27.8 µs** |
| HTTP writes (`PUT /v1/kv/{key}`, in-process server, keep-alive) | **96,803 ops/s**, p99 **156.3 µs** |
| HTTP reads (`GET /v1/kv/{key}`) | **110,672 ops/s**, p99 **113.7 µs** |
| Bloom speedup, negative lookups (key absent, 16 overlapping tables) | **22.2x** (90,443 to 2,006,874 ops/s) |
| Bloom speedup, positive lookups (key present in 1 of 16 tables) | **8.1x** (169,173 to 1,374,329 ops/s) |
| Bloom false-positive rate (10 bits/key, k=7) | **0.82%** (13,041 of 1,599,544 checks; the theoretical rate is about 0.82%) |
| Durable writes (`sync=always`, F_FULLFSYNC) | 1,917 ops/s at c=8, 11,863 at c=64, **40,153 at c=256** (group commit) |
| Removing one key for good from 1 GiB | Purge: **62 ms**, 32 MiB written. Delete + Compact: 1,783 ms, 1,007 MiB written |

Spread over the five runs:

| Metric | Min | Max |
|---|---|---|
| Engine writes | 302,222 | 305,883 |
| Engine reads | 1,282,340 | 1,300,580 |
| HTTP writes | 95,270 | 97,407 |
| HTTP reads | 107,902 | 115,333 |
| Bloom speedup, negative | 21.67x | 22.58x |
| Bloom speedup, positive | 7.87x | 8.12x |

### Compared with the version before Purge

The numbers this file showed before (measured on macOS 14.5) were higher, for example 373,985
engine writes/s and 155,343 HTTP writes/s. To see whether the code or the machine changed, I built
the last commit before Purge (`9781524`) and ran it on the same day, alternating with the new one,
five runs each. Median run of each
([`all-sync-interval-9781524.json`](benchmarks/all-sync-interval-9781524.json) is the old one):

| Metric | Old code, today | New code, today | Old code, five-run range |
|---|---|---|---|
| Engine writes/s | 303,925 | 303,435 | 298,049 to 311,036 |
| Engine reads/s | 1,259,910 | 1,298,765 | 1,259,910 to 1,289,370 |
| HTTP writes/s | 95,327 | 96,803 | 95,327 to 97,010 |
| HTTP reads/s | 111,861 | 110,672 | 107,496 to 114,863 |
| Bloom speedup, negative | 22.66x | 22.19x | 21.49x to 22.97x |
| Bloom speedup, positive | 8.08x | 8.12x | 7.82x to 8.26x |

The two versions perform the same here. The drop from the earlier figures comes from the machine's
environment, not from the engine. The OS is the change I know of, but I have not tracked down the
cause.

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
| write | 200000 | 0.659 | 303435 | 20.2 | 43.3 | 61.2 | 3053.8 | 0 |
| read | 200000 | 0.154 | 1298765 | 4.8 | 14.5 | 27.8 | 139.2 | 0 |

Writes are bounded by the group-commit handoff, not by the WAL or the memtable: with one thread the
same workload with `-sync never` does about 412k Puts/s with a p50 of 1.9 µs
([`engine-sync-never-c1.json`](benchmarks/engine-sync-never-c1.json)), and adding threads mostly
adds queueing.
Each group costs one `write(2)` for the WAL plus waking the waiting threads, and on macOS every
wakeup is a kernel call. Reads take no lock on the memtable path and scale with cores.

### http (in-process)

`ops = n/4 = 50000`. The real `HttpServer` on `127.0.0.1:0` and 8 client threads, each with one
keep-alive connection, all in one process.

| phase | ops | seconds | ops/s | p50 µs | p95 µs | p99 µs | max µs | errors |
|---|---|---|---|---|---|---|---|---|
| write | 50000 | 0.517 | 96803 | 76.8 | 118.7 | 156.3 | 3247.6 | 0 |
| read | 50000 | 0.452 | 110672 | 71.9 | 98.1 | 113.7 | 263.7 | 0 |

### bloom (keys=200000, tables=16, lookups=100000)

The 200,000 even-numbered keys are written in random order into 16 flushes, which gives 16
overlapping tier-0 SSTables with auto-compaction off. Each table spans the whole key range, so the
range check never rules a table out. Negative lookups use odd-numbered keys, which fall inside every
table's range, so only the bloom filter can skip a table.

| lookup | bloom | ops/s | p50 µs | p99 µs | block reads/lookup | bloom checks | bloom negatives | false positives | errors |
|---|---|---|---|---|---|---|---|---|---|
| negative | off | 90443 | 85.2 | 147.3 | 15.995 | 0 | 0 | 0 | 0 |
| negative | on | 2006874 | 0.9 | 30.9 | 0.130 | 1599544 | 1586503 | 13041 | 0 |
| positive | off | 169173 | 43.5 | 108.9 | 8.511 | 0 | 0 | 0 | 0 |
| positive | on | 1374329 | 4.5 | 26.5 | 1.062 | 851054 | 744898 | 6156 | 0 |

| lookup | speedup (on vs off) |
|---|---|
| negative | 22.19x |
| positive | 8.12x |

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

Cadi DB has three WAL sync modes (`always`, `interval`, `never`). The server binary defaults to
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
| always | write | 1917 | 4257.4 | 6263.1 | 7044.2 | 23368.0 | 0 |
| always | read | 1200180 | 4.9 | 15.0 | 33.5 | 2083.9 | 0 |
| interval | write | 303435 | 20.2 | 43.3 | 61.2 | 3053.8 | 0 |
| interval | read | 1298765 | 4.8 | 14.5 | 27.8 | 139.2 | 0 |
| never | write | 311072 | 21.1 | 46.4 | 67.8 | 2966.8 | 0 |
| never | read | 1259842 | 4.5 | 15.8 | 35.5 | 389.4 | 0 |

### HTTP in-process (ops=50000, c=8)

| sync | phase | ops/s | p50 µs | p95 µs | p99 µs | max µs | errors |
|---|---|---|---|---|---|---|---|
| always | write | 1843 | 3957.0 | 6534.9 | 8312.0 | 24575.8 | 0 |
| always | read | 106506 | 72.7 | 107.6 | 154.0 | 7232.5 | 0 |
| interval | write | 96803 | 76.8 | 118.7 | 156.3 | 3247.6 | 0 |
| interval | read | 110672 | 71.9 | 98.1 | 113.7 | 263.7 | 0 |
| never | write | 96863 | 78.6 | 124.1 | 160.1 | 3264.7 | 0 |
| never | read | 107822 | 73.2 | 101.8 | 122.8 | 271.7 | 0 |

### Group commit under `sync=always`

With `sync=always`, every acknowledged write is on stable media. The writer at the head of the queue
batches all requests that are waiting (up to 1024 requests or 4 MiB) into one WAL append and one
`F_FULLFSYNC`. Throughput therefore grows with the number of concurrent writers, while latency stays
close to one fsync:

```
build/cadibench engine -sync always -c 64  -n 100000 -json benchmarks/engine-sync-always-c64.json
build/cadibench engine -sync always -c 256 -n 100000 -json benchmarks/engine-sync-always-c256.json
```

| concurrency | write ops/s | p50 µs | p99 µs |
|---|---|---|---|
| 8 | 1917 | 4257.4 | 7044.2 |
| 64 | 11863 | 5274.2 | 8387.7 |
| 256 | 40153 | 6077.7 | 10427.8 |

At c=64 and c=256 the read phase has a much higher p99 (0.7 ms and 3.2 ms). That comes from running
64 or 256 threads on 8 cores (scheduler queueing), not from the engine; read throughput stays
between 1.26M and 1.44M ops/s.

### Takeaways

- `interval` (default fsync every 100 ms) and `never` write at about the same speed here (303k and
  311k). `interval` loses at most about 100 ms of acknowledged writes if the machine loses power. A
  process crash loses nothing, because data is already in the OS page cache.
- `always` is limited by F_FULLFSYNC latency on macOS. Use many concurrent writers or `POST
  /v1/batch` to amortize each fsync. On Linux, expect much higher numbers.
- The sync mode has no clear effect on reads.
- Over HTTP, a request takes about 70 to 80 µs end to end (p50), and that dominates the engine cost.
  For bulk loads use `/v1/batch`, or embed the C++ library directly.

## 3. Purge: removing keys for good

`Delete` only hides a key. To get its old values out of the files you either run `Compact`, which
rewrites everything, or [`Purge`](docs/PURGE.md), which rewrites only the tables that hold the key.

```
build/cadibench purge -json benchmarks/purge.json
```

Raw JSON: [`benchmarks/purge.json`](benchmarks/purge.json)

**How it is measured.** 2,000,000 keys with 500-byte random values are written once each, in random
order, with compaction running inline, so every run builds the same database: 34 tables,
1,007 MiB, in tiers of 2, 2, 6 and 24 tables. Each measurement works on a fresh, fsynced copy of
that directory, with auto-compaction off so nothing else runs during a timed call. The single-key
purges all run one after another on one copy, because a purge leaves every table where it was.
Sync mode is `interval`; a purge syncs its mark in every mode. After each case the benchmark checks
that the removed keys read as missing, that 1,000 sampled keys (less any removed ones) still have
their values, and that no file contains the bytes of a removed key. There were no errors.

| case | calls | keys per call | median ms | p95 ms | MiB written per call | tables rewritten | median ms over five runs |
|---|---|---|---|---|---|---|---|
| Delete + Compact | 3 | 1 | 1,783 | 1,822 | 1,007 | 34 | 964 to 1,783 |
| Purge | 20 | 1 | 62 | 77 | 32 | 2 | 51 to 95 |
| Purge, 100 keys in one call | 3 | 100 | 1,140 | 1,203 | 922 | 31 | 769 to 1,634 |
| Purge, 100 keys one at a time | 100 | 1 | 63 | 73 | 32 | 2 | 49 to 93 |

The saved file is the middle one of five runs, ordered by the single-key purge. In it, the 100 calls
one at a time took 6.4 s and wrote 3,144 MiB in total.

**How to read it.**

- One key: Purge wrote 31 times less than Delete + Compact. It was 13 to 34 times faster across the
  five runs. Times moved a lot from run to run and I don't know why; the byte counts did not move.
- "Tables rewritten" is 2 for one key: the 32 MiB table that holds it, and the tiny table that the
  purge's own flush creates for the delete marker, which ends up empty and is removed.
- One call for 100 keys beats 100 calls, because a table with several of the keys is rewritten once.
- 100 random keys are spread over 31 of the 34 tables. At that point Purge does about the same work
  as a full compaction, and was not reliably faster (in one run it took 1,634 ms against 1,207 ms).

**Limits.**

- The cost grows with the number of tables that hold the key. Here each key has one copy. A key
  that was overwritten many times can sit in several tables.
- One key in one 32 MiB table still means rewriting 32 MiB.
- Purge flushes the memtable first. It was empty here, so a busy database pays up to one memtable
  (4 MiB by default) more.
- "MiB written" counts table files only, not the log or the `MANIFEST`.
- The files were in the OS page cache, and this is one machine with macOS `F_FULLFSYNC`.

## Reproducing

```sh
make bench                 # = bin/cadibench all -json bench.json
make bench-quick           # smoke run, a few seconds
bin/cadibench purge        # about 1 GiB of data; needs a few GiB free under $TMPDIR
bin/cadibench http -url http://localhost:7070 -token "$CADICONT_TOKEN"   # against a running server
```

`bench.json` and `bench-quick.json` written to the project root are gitignored. Copy a report into
`benchmarks/` to keep it.
