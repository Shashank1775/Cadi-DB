# On-disk format

This is the byte-level layout of everything CadiCont writes to its data directory. You only need it if you are debugging a data directory, writing a tool that reads SSTables directly, or changing the engine.

All integers are little-endian. CRC = CRC-32C (Castagnoli). `uvarint` = LEB128 unsigned varint (7 bits
per byte, low bits first, high bit set on every byte but the last; at most 10 bytes).

## 1. Files in the data directory

| Name | Meaning |
|---|---|
| `LOCK` | process lock (flock) |
| `MANIFEST` | current table set (JSON, section 5) |
| `MANIFEST.tmp` | in-progress manifest write; deleted on Open if present |
| `NNNNNN.log` | WAL file, number formatted `%06d` (more digits when > 999999) |
| `NNNNNN.sst` | SSTable, same numbering |

WALs and SSTs share one monotonically increasing file-number counter (starting at 1).
The stem is parsed as an unsigned decimal number; files that don't match are ignored.

## 2. Entry encoding (shared by WAL payloads and SST data blocks)

```
entry := kind:u8 | uvarint(len(key)) | uvarint(len(value)) | key | value
kind  := 0 (delete/tombstone) | 1 (put) | 2 (purge mark, WAL only)
```
For a delete or a purge mark, `len(value) = 0` and no value bytes follow.

A purge mark (kind 2) says "purge this key" (see [PURGE.md](PURGE.md)). It appears only in WAL
payloads. Replay applies it to the memtable as a tombstone and remembers the key as a pending
purge (section 6). A data block of an SSTable never contains kind 2: writers refuse to write it
and readers treat it as corruption. Users cannot create one through `Batch`.

## 3. WAL record framing

```
record  := crc:u32 | len:u32 | payload[len]
crc     := CRC32C(payload)
payload := entry entry ...        // exactly one batch, entries in batch order, never empty
```
Replay of one file: read 8-byte header; stop (no error) if fewer than 8 bytes remain, if
`len == 0 || len > MaxBatchBytes`, if fewer than `len` bytes remain, if the CRC mismatches, or if the
payload fails to decode completely. Everything before the stopping point is applied. Replay then
continues with the next WAL file (oldest-first by number).

## 4. SSTable layout

```
[data block 0][crc32c(block 0):u32]
[data block 1][crc32c(block 1):u32]
...
[bloom block][crc32c(bloom):u32]        // omitted entirely when no filter (bloomOff = bloomLen = 0)
[index block][crc32c(index):u32]
[footer: 48 bytes]
```

- **Data block**: entries (section 2) sorted strictly ascending by key, one entry per key. Append entries
  until the block's byte length >= `BlockSize`, then cut. Every block holds >= 1 entry. Tombstones are
  stored as kind 0. An SST is never written with zero entries.
- **Bloom block**: `bitArray[nbytes] | k:u8`.
  - `nbits = max(64, nKeys*bitsPerKey)` rounded up to a multiple of 8; `nbytes = nbits/8`.
  - `k = clamp(round(bitsPerKey * 0.69), 1, 30)`.
  - Hash: `h = fmix64(fnv1a64(key))`; `h1 = (uint32_t)h`; `h2 = (uint32_t)(h >> 32)`;
    `for (uint32_t i = 0; i < k; i++) { bit = (h1 + i*h2) % (uint32_t)nbits; arr[bit/8] |= 1 << (bit%8); }`
    (uint32 wrap-around arithmetic). Lookup tests the same bits; all set ⇒ maybe present.
  - `fnv1a64`: 64-bit FNV-1a, offset basis `14695981039346656037`, prime `1099511628211`.
  - `fmix64(x)`: `x ^= x>>33; x *= 0xff51afd7ed558ccd; x ^= x>>33; x *= 0xc4ceb9fe1a85ec53; x ^= x>>33`.
  - Filter covers every key in the table, including tombstoned keys.
- **Index block**:
  ```
  uvarint(len(smallest)) | smallest
  uvarint(numBlocks)
  numBlocks × ( uvarint(len(lastKey)) | lastKey | uvarint(offset) | uvarint(length) )
  ```
  `offset`/`length` locate the block bytes, **excluding** its trailing 4-byte CRC. Largest key of the
  table = last block's `lastKey`.
- **Footer** (exactly 48 bytes, six u64 LE): `bloomOff | bloomLen | indexOff | indexLen | entryCount | magic`.
  `bloomLen`/`indexLen` exclude the CRC (the CRC sits at `off+len`). `entryCount` counts all entries
  incl. tombstones. `magic = 0x544E4F4349444143` (the ASCII bytes `CADICONT` read as a little-endian
  u64, so the last 8 file bytes are ASCII `CADICONT`).
- **Writer**: write to `NNNNNN.sst`, fsync the file before it is referenced by a MANIFEST.
- **Reader**: open file, read footer, verify magic and size, read + CRC-check index and bloom into
  memory, keep the file open, read data blocks with `pread` and verify the CRC on every read. Any
  mismatch → a corruption error (`lsm::Code::kCorrupt`).

## 5. MANIFEST (JSON)

```json
{"version":1,"next_file_num":42,"tables":[{"num":40,"seq":40,"tier":0},{"num":37,"seq":31,"tier":1}]}
```
- `version`: format version, always `1` (Open rejects others as corrupt).
- `next_file_num`: next unused file number at write time.
- `tables`: every live table, sorted by `seq` descending. `num` = file number, `seq` = shadowing
  order (higher = newer), `tier` = size tier (0 = fresh flush). Several tables may share a `seq`
  and `tier`: compaction splits its output into tables of about `max_table_bytes`, and together
  they are one sorted *run*. The tables of a run have disjoint key ranges, so at most one of them
  can hold a given key, and any table of a newer `seq` shadows all of them. Within one `seq` the
  list is ordered by smallest key. Tier 0 tables come from single flushes and are never split.
- `purges` (optional): `"purges":[{"key":"6b6579","seq":40}]`, the purges that are marked but not yet
  carried out. `key` is the key in lowercase hex (never empty), `seq` is the `seq` of the table the
  mark was flushed into: no table with `seq <=` that value may keep an entry for the key, except
  that the table with exactly that `seq` keeps a put (it was written after the mark). The array
  is written only when it is not empty, sorted by key, so a MANIFEST without pending purges is
  byte for byte what older versions wrote. A key listed twice keeps the highest `seq`; a
  malformed entry (not an object, bad hex, missing or non-numeric `seq`) makes Open fail as
  corrupt. When a compaction removes the table with a pending purge's `seq`, the purge takes the
  `seq` of the compaction's output in the same MANIFEST write.
- Atomic write: write `MANIFEST.tmp` → `fsync` → close → `rename` to `MANIFEST` → `fsync` the directory.
- Missing `MANIFEST` = empty table set (new database).

## 6. Recovery procedure (Open)

1. Create `dir` (and parents) if needed; acquire `LOCK`; delete `MANIFEST.tmp` if present.
2. Read `MANIFEST` (if present); open every listed table (missing/corrupt ⇒ Open fails as corrupt).
3. List the directory: delete every `*.sst` not in the manifest (orphans from crashed
   flush/compaction); collect `*.log` numbers.
4. `nextFileNum = max(manifest.next_file_num, highestFileNumberSeen + 1, 1)`.
5. Replay all WALs oldest-first into one memtable (see the torn-tail rules in section 3). Keys of
   purge marks (kind 2) are collected as well.
6. If that memtable is non-empty: write it as an SST (new file number, `seq = num`, tier 0) and
   commit MANIFEST (Flushes++). The same MANIFEST write adds a pending purge `{key, seq = num}` for
   every mark. Only then are the logs deleted, so a mark is never only in a log that is about to go.
7. Delete all replayed WAL files. Create a fresh WAL with a new file number.
8. Carry out every pending purge, those just added and those that were already in the MANIFEST:
   for each table with `seq <=` the purge's `seq` whose key range, bloom filter and data block say
   it holds the key, write a copy of the table without the key (same `seq` and tier, new file
   number; no file if nothing is left), then commit one MANIFEST that swaps the tables and clears
   the purges. The replaced files are unlinked as soon as nothing holds them. Then write the
   MANIFEST once more (always at least once during Open so a new DB has one). This last write ends
   with a directory fsync, which makes the unlinks durable before Open returns.
9. Start the flusher, syncer (`interval` sync mode only) and compactor threads; nudge the compactor.

## 7. Durability notes

- `always`: every commit group's WAL bytes are fsynced before any write in the group is acknowledged.
  The directory entry of each new WAL is fsynced when the WAL is created.
- `interval`: a background thread fsyncs the active WAL every `sync_interval` when it has unsynced
  bytes. When the memtable rotates, the retired WAL and the directory entry of the new WAL are handed
  to that thread and fsynced right away, off the commit path.
- `never`: no fsync on the write path or at rotation.
- In every mode, `Close` fsyncs the active WAL, SSTables are fsynced before a MANIFEST references them,
  and the MANIFEST is replaced atomically (section 5).
- `Purge` writes its mark with an fsync in every mode, and in `interval` and `never` also fsyncs the
  directory so the log's name is durable.
- If the MANIFEST write fails after its rename, the file on disk may already list the new tables.
  The engine then leaves them in place; recovery removes any table the MANIFEST does not list.
- This is a compatible extension: a data directory written without purges is unchanged, and the
  engine opens directories written before purges existed. An older engine that opens a directory
  with pending purges ignores the field and so would not finish them.
- On macOS every fsync is `fcntl(F_FULLFSYNC)`, which also flushes the drive's write cache.

