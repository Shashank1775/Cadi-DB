# CadiCont benchmarks

All numbers come from `cmd/cadibench`. The raw JSON reports (`-json`) are in
[`benchmarks/`](benchmarks/), next to this file.

## Machine and setup

| Item | Value |
|---|---|
| Machine | Apple M3 (Mac15,12; 8 cores: 4 performance + 4 efficiency), 16 GiB RAM, internal SSD (APFS) |
| OS | macOS 14.5 (Darwin 23.5.0), darwin/arm64 |
| Go | go1.27.4 (the module targets Go 1.22 semantics) |
| Date | 2026-11-30 |
| Data dir | `os.MkdirTemp` on the internal APFS volume, deleted after each run |
| Workload defaults | `n=200000`, `c=8` goroutines, 100-byte random values, keys `key%016d`, seed 1 |

**fsync on macOS.** Go's `(*os.File).Sync` on darwin issues `fcntl(F_FULLFSYNC)`, not plain
`fsync(2)`. `F_FULLFSYNC` makes the drive flush its own write cache to stable media, which is the
only way to get real durability on Apple hardware. It costs about **4 to 5 ms per call** on this
machine. Linux `fsync` on a typical NVMe SSD costs much less (often tens to hundreds of µs), so
`sync=always` numbers on Linux servers should be far higher than the ones below. The
`interval` and `never` numbers do not depend on fsync latency.

Latencies are per operation in microseconds, measured with `time.Now`/`time.Since`; percentiles use
nearest rank. Throughput is operations per wall-clock second of each phase. Every run below finished
with **0 errors**.

## Headline numbers

Default command `go run ./cmd/cadibench all` (`sync=interval`, the cadibench default):

| Metric | Result |
|---|---|
| Engine writes (embedded `Put`, 8 goroutines) | **432,782 ops/s**, p99 **37.9 µs** |
| Engine reads (embedded `Get`, 8 goroutines) | **1,084,692 ops/s**, p99 **52.4 µs** |
| HTTP writes (`PUT /v1/kv/{key}`, in-process server, keep-alive) | **116,694 ops/s**, p99 **236.2 µs** |
| HTTP reads (`GET /v1/kv/{key}`) | **127,811 ops/s**, p99 **276.1 µs** |
| Bloom speedup, negative lookups (key absent, 16 overlapping tables) | **6.02x** (87,341 to 525,815 ops/s) |
| Bloom speedup, positive lookups (key present in 1 of 16 tables) | **5.64x** (159,987 to 902,890 ops/s) |
| Bloom false-positive rate (10 bits/key, k=7) | **0.82%** (13,099 of 1,599,704 checks; the theoretical rate is about 0.82%) |
| Durable writes (`sync=always`, F_FULLFSYNC) | 1,790 ops/s at c=8, 11,172 at c=64, **42,049 at c=256** (group commit) |

Two more runs of the same command were within a few percent of these numbers (engine writes 430k to
431k ops/s, engine reads 1.07M ops/s, HTTP 117k/132k ops/s; bloom speedups 5.7x to 5.9x for negative
and 4.9x to 5.5x for positive lookups). The positive-lookup "bloom on" number varies the most because
each lookup takes only about 1 µs.

## 1. Full run: `cadibench all` (sync=interval)

```
go run ./cmd/cadibench all -json benchmarks/all-sync-interval.json
```

Raw JSON: [`benchmarks/all-sync-interval.json`](benchmarks/all-sync-interval.json)

```
# cadibench all (n=200000, c=8, value=100B, sync=interval, quick=false, go=go1.27.4, darwin/arm64, cpus=8)
```

### engine

| phase | ops | seconds | ops/s | p50 µs | p95 µs | p99 µs | max µs | errors |
|---|---|---|---|---|---|---|---|---|
| write | 200000 | 0.462 | 432782 | 12.2 | 25.3 | 37.9 | 8581.4 | 0 |
| read | 200000 | 0.184 | 1084692 | 4.7 | 12.0 | 52.4 | 2412.7 | 0 |

### http (in-process)

`ops = n/4 = 50000`. A real `net/http` server on `127.0.0.1:0` and a keep-alive client with 8 idle
connections, both in one process.

| phase | ops | seconds | ops/s | p50 µs | p95 µs | p99 µs | max µs | errors |
|---|---|---|---|---|---|---|---|---|
| write | 50000 | 0.428 | 116694 | 57.0 | 111.8 | 236.2 | 5648.5 | 0 |
| read | 50000 | 0.391 | 127811 | 47.1 | 114.0 | 276.1 | 6827.9 | 0 |

### bloom (keys=200000, tables=16, lookups=100000)

The 200,000 even-numbered keys are written in random order into 16 flushes, which gives 16
overlapping tier-0 SSTables with auto-compaction off. Each table spans the whole key range, so the
range check never rules a table out. Negative lookups use odd-numbered keys, which fall inside every
table's range, so only the bloom filter can skip a table.

| lookup | bloom | ops/s | p50 µs | p99 µs | block reads/lookup | bloom checks | bloom negatives | false positives | errors |
|---|---|---|---|---|---|---|---|---|---|
| negative | off | 87341 | 67.1 | 441.9 | 15.997 | 0 | 0 | 0 | 0 |
| negative | on | 525815 | 15.2 | 22.5 | 0.131 | 1599704 | 1586605 | 13099 | 0 |
| positive | off | 159987 | 31.9 | 329.9 | 8.515 | 0 | 0 | 0 | 0 |
| positive | on | 902890 | 5.6 | 66.6 | 1.062 | 851459 | 745289 | 6170 | 0 |

| lookup | speedup (on vs off) |
|---|---|
| negative | 6.02x |
| positive | 5.64x |

How to read this table:

- **Negative, bloom off.** Every lookup reads one data block from each of the 16 tables (15.997
  block reads per lookup) and finds nothing.
- **Negative, bloom on.** 99.2% of table probes are rejected by the filter. Only false positives
  reach the disk: 0.131 block reads per lookup.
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
go run ./cmd/cadibench engine -sync always -json benchmarks/engine-sync-always.json
go run ./cmd/cadibench http   -sync always -json benchmarks/http-sync-always.json
go run ./cmd/cadibench engine -sync never  -json benchmarks/engine-sync-never.json
go run ./cmd/cadibench http   -sync never  -json benchmarks/http-sync-never.json
```

### Engine (n=200000, c=8)

| sync | phase | ops/s | p50 µs | p95 µs | p99 µs | max µs | errors |
|---|---|---|---|---|---|---|---|
| always | write | 1790 | 4581.3 | 6292.8 | 7209.6 | 38495.0 | 0 |
| always | read | 1064163 | 4.8 | 12.9 | 59.2 | 1741.4 | 0 |
| interval | write | 432782 | 12.2 | 25.3 | 37.9 | 8581.4 | 0 |
| interval | read | 1084692 | 4.7 | 12.0 | 52.4 | 2412.7 | 0 |
| never | write | 474211 | 12.4 | 25.7 | 37.3 | 4312.3 | 0 |
| never | read | 1086828 | 4.5 | 11.6 | 57.6 | 1788.0 | 0 |

### HTTP in-process (ops=50000, c=8)

| sync | phase | ops/s | p50 µs | p95 µs | p99 µs | max µs | errors |
|---|---|---|---|---|---|---|---|
| always | write | 1745 | 4496.9 | 7007.0 | 8676.1 | 31060.8 | 0 |
| always | read | 126230 | 54.2 | 121.3 | 209.4 | 2230.0 | 0 |
| interval | write | 116694 | 57.0 | 111.8 | 236.2 | 5648.5 | 0 |
| interval | read | 127811 | 47.1 | 114.0 | 276.1 | 6827.9 | 0 |
| never | write | 120827 | 57.4 | 112.2 | 218.0 | 3833.2 | 0 |
| never | read | 128925 | 51.1 | 114.2 | 221.4 | 4545.2 | 0 |

### Group commit under `sync=always`

With `sync=always`, every acknowledged write is on stable media. One writer goroutine batches all
requests that are waiting (up to 1024 requests or 4 MiB) into one WAL append and one
`F_FULLFSYNC`. Throughput therefore grows with the number of concurrent writers, while latency stays
close to one fsync:

```
go run ./cmd/cadibench engine -sync always -c 64  -n 100000 -json benchmarks/engine-sync-always-c64.json
go run ./cmd/cadibench engine -sync always -c 256 -n 100000 -json benchmarks/engine-sync-always-c256.json
```

| concurrency | write ops/s | p50 µs | p99 µs | writes per fsync (approx.) |
|---|---|---|---|---|
| 8 | 1790 | 4581.3 | 7209.6 | about 8 |
| 64 | 11172 | 5556.8 | 8413.6 | about 60 |
| 256 | 42049 | 5775.0 | 10416.7 | about 240 |

At c=64 and c=256 the read phase has a much higher p99 (1.1 ms and 4.6 ms). That comes from running
64 or 256 goroutines on 8 cores (scheduler queueing), not from the engine; read throughput stays
around 1M ops/s.

### Takeaways

- `interval` (default fsync every 100 ms) costs only about 10% of write throughput compared with
  `never`, and loses at most about 100 ms of acknowledged writes if the machine crashes. A process
  crash loses nothing, because data is already in the OS page cache.
- `always` is limited by F_FULLFSYNC latency on macOS. Use many concurrent writers or `POST
  /v1/batch` to amortize each fsync. On Linux, expect much higher numbers.
- The sync mode does not affect reads.
- Over HTTP, request handling costs about 50 µs per operation, and that dominates the engine cost.
  For bulk loads use `/v1/batch`, or embed the Go package directly.

## Reproducing

```sh
make bench                 # = go run ./cmd/cadibench all -json bench.json
make bench-quick           # smoke run, under 60 s
go run ./cmd/cadibench http -url http://localhost:7070 -token "$CADICONT_TOKEN"   # against a running server
```

`bench.json` and `bench-quick.json` written to the project root are gitignored. Copy a report into
`benchmarks/` to keep it.
