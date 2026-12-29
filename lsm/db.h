// Package lsm: CadiCont's embeddable LSM-tree key-value engine.
//
// Keys and values are arbitrary byte strings ordered by unsigned lexicographic
// comparison (memcmp). All methods of DB are safe to call from multiple threads.
// Input strings may be reused by the caller as soon as a call returns (the engine
// copies them), and every returned string is owned by the caller.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/status.h"

namespace lsm {

// Size limits.
inline constexpr size_t kMaxKeySize = 16 << 10;    // 16 KiB; longer keys are rejected
inline constexpr size_t kMaxValueSize = 64 << 20;  // 64 MiB; longer values are rejected

// Scan limits.
inline constexpr int kDefaultScanLimit = 100;  // used when ScanOptions::limit <= 0
inline constexpr int kMaxScanLimit = 10000;    // ScanOptions::limit is clamped to this

// kMaxBatchBytes is the maximum encoded size of one batch (sum over entries of
// 1 + uvarintLen(len(key)) + uvarintLen(len(value)) + len(key) + len(value)).
inline constexpr size_t kMaxBatchBytes = size_t{1} << 30;  // 1 GiB

// SyncMode controls WAL durability.
enum class SyncMode {
  kAlways = 0,  // fsync the WAL once per commit group before acknowledging (default)
  kInterval,    // background fsync every Options::sync_interval; acks before fsync
  kNever,       // no fsync on the write path or at rotation; only Close fsyncs
};

// SyncModeName returns "always", "interval" or "never" ("SyncMode(N)" otherwise).
std::string SyncModeName(SyncMode m);

// ParseSyncMode parses "always", "interval", "never" (case-insensitive, surrounding
// whitespace ignored). The empty string parses as kAlways. Anything else returns
// InvalidArgument with the bad input in the message.
Status ParseSyncMode(std::string_view s, SyncMode* out);

// Logger receives background-event log lines (flush, compaction, recovery).
using Logger = std::function<void(const std::string&)>;

// Options configures Open. A default-constructed Options means "all defaults";
// defaults are applied for any numeric field <= 0 unless stated otherwise.
struct Options {
  // Approximate active-memtable size (bytes) that triggers rotation. Default 4 MiB.
  int64_t memtable_size = 0;

  SyncMode sync_mode = SyncMode::kAlways;

  // Background fsync period for SyncMode::kInterval. Default 100ms.
  std::chrono::nanoseconds sync_interval{0};

  // 0 => default 10. < 0 => no bloom filters for new tables. Values above 32 are clamped.
  int bloom_bits_per_key = 0;

  // Target data block size in bytes. Default 4096.
  int block_size = 0;

  // A tier with >= tier_fanout sorted runs is compacted (one run may be several tables, see
  // max_table_bytes). Default 4. 1 is treated as 2.
  int tier_fanout = 0;

  // Writers stall while a rotation is needed and this many immutable memtables are
  // already waiting to be flushed. Default 2.
  int max_immutable_memtables = 0;

  // Writers stall while the number of tier-0 tables is >= this value. Only enforced
  // when auto-compaction is enabled. Default 12.
  int l0_stop_writes = 0;

  // Turns off the background compactor (manual Compact still works).
  bool disable_auto_compaction = false;

  // Compaction splits its output into tables of roughly this many bytes, all with the
  // same seq and tier and with disjoint key ranges (together they are one sorted run).
  // It bounds how much Purge has to rewrite to remove one key. Default 32 MiB.
  int64_t max_table_bytes = 0;

  // Runs flushes and compactions on the calling thread, inside the write that caused
  // them, instead of on background threads. The engine then starts no threads and does
  // the same file operations in the same order every time, which the crash simulator
  // and the WebAssembly build rely on. Not allowed with SyncMode::kInterval.
  bool inline_background = false;

  // Background-event logs. Empty => discard.
  Logger logger;
};

// KV is one Scan result. value is empty when ScanOptions::keys_only is set.
struct KV {
  std::string key;
  std::string value;
};

// ScanOptions selects a key range. All bounds are optional (empty = unset).
struct ScanOptions {
  std::string start;   // inclusive lower bound; empty = from the first key
  std::string end;     // exclusive upper bound; empty = no upper bound
  std::string prefix;  // only keys with this prefix; intersected with [start, end)
  int limit = 0;       // max items; <= 0 => kDefaultScanLimit; > kMaxScanLimit => kMaxScanLimit
  bool keys_only = false;
};

// ScanResult holds one page. has_next == false GUARANTEES the range is exhausted;
// otherwise next is the first key not returned (use it as start for the next page).
struct ScanResult {
  std::vector<KV> items;
  bool has_next = false;
  std::string next;
};

class DB;

// Batch is an ordered list of puts and deletes applied atomically by DB::Write.
// Not safe for concurrent use. Within one batch, a later op on the same key wins.
class Batch {
 public:
  void Put(std::string_view key, std::string_view value);  // empty value is a value, not a delete
  void Delete(std::string_view key);
  int Len() const { return ops_; }                      // number of ops
  size_t Size() const { return data_.size(); }          // encoded payload size (WAL entry encoding)
  void Reset();                                         // remove all ops, keep capacity

  // Validate checks every op in order (first invalid op wins), then the total size.
  Status Validate() const;

  // Data is the encoded payload: exactly the bytes of one WAL record.
  const std::string& Data() const { return data_; }
  int Puts() const { return puts_; }
  int Deletes() const { return deletes_; }

 private:
  friend class DB;  // DB::Impl::Purge appends purge marks, which users cannot create
  friend struct DBTestPeer;

  void PurgeMark(std::string_view key);

  std::string data_;
  int ops_ = 0;
  int puts_ = 0;
  int deletes_ = 0;
};

// Stats is a point-in-time snapshot. Counters are cumulative since Open. The field
// names (in snake_case) are part of the HTTP API (GET /v1/stats) and the Node client.
struct Stats {
  // Gauges
  int64_t memtable_bytes = 0;         // approx size of active memtable
  int64_t memtable_entries = 0;       // entries (incl. tombstones) in active memtable
  int64_t immutable_memtables = 0;    // memtables waiting to be flushed
  int64_t tables = 0;                 // live SSTables in the current version
  std::vector<int64_t> tables_per_tier;  // index = tier; size = highest tier + 1; empty when no tables
  int64_t table_bytes = 0;            // sum of live SSTable file sizes
  int64_t table_entries = 0;          // sum of footer entryCount (incl. tombstones)
  uint64_t next_file_num = 0;
  bool bloom_enabled = false;         // runtime toggle state (SetBloomEnabled)
  std::string sync_mode;              // SyncModeName()
  bool auto_compaction = false;       // !disable_auto_compaction

  // Operation counters
  uint64_t gets = 0;     // Get calls (hits + misses)
  uint64_t puts = 0;     // put entries committed (Put calls + puts inside batches)
  uint64_t deletes = 0;  // delete entries committed
  uint64_t batches = 0;  // committed write requests (each Put/Delete/Write call = 1)
  uint64_t scans = 0;    // Scan calls

  // Write path counters
  uint64_t write_groups = 0;  // group commits
  uint64_t wal_syncs = 0;     // fsync calls on WAL files
  uint64_t wal_bytes = 0;     // bytes appended to WAL files (incl. record headers)
  uint64_t write_stalls = 0;  // times a write group had to wait (immutable limit or L0 stop)

  // Background counters
  uint64_t flushes = 0;                   // memtables written to SSTables (incl. recovery flush)
  uint64_t compactions = 0;               // completed compactions (auto + manual)
  uint64_t compaction_bytes_written = 0;  // bytes of SSTables written by compaction
  uint64_t purges = 0;                    // completed Purge calls

  // Read path counters (point lookups via Get only)
  uint64_t table_probes = 0;           // (Get, table) pairs whose [smallest,largest] contained the key
  uint64_t bloom_checks = 0;           // probes where a bloom filter was consulted
  uint64_t bloom_negatives = 0;        // bloom said "definitely absent" => block read skipped
  uint64_t bloom_false_positives = 0;  // bloom said "maybe", block read, key absent from that table
  uint64_t table_block_reads = 0;      // data blocks read from disk by Get
};

// PurgedTable is one SSTable that Purge replaced.
struct PurgedTable {
  uint64_t old_num = 0;
  uint64_t new_num = 0;  // 0 when nothing was left to write
  int tier = 0;
  int64_t old_bytes = 0;
  int64_t new_bytes = 0;
};

// PurgeReceipt says what Purge did. It never contains the purged keys or values.
struct PurgeReceipt {
  int64_t keys = 0;              // distinct keys requested
  int64_t versions_removed = 0;  // table entries dropped: old values and tombstones
  int64_t tables_checked = 0;    // live tables at or below the purge point
  int64_t tables_ruled_out = 0;  // of those, skipped without reading a data block
  std::vector<PurgedTable> rewritten;
  std::vector<std::string> files_removed;  // names of the logs and tables deleted
  int64_t bytes_read = 0;     // size of the tables that were rewritten
  int64_t bytes_written = 0;  // size of their replacements
  int64_t live_bytes = 0;     // size of all live tables when the rewrite started, which is
                              // what a full Compact would have had to read
  std::chrono::microseconds elapsed{0};
};

// DB is an open database. Create one with DB::Open.
class DB {
 public:
  // Open opens (creating if needed) the database in dir and runs recovery (see
  // docs/FORMAT.md). Returns kLocked if another process holds the directory lock and
  // kCorrupt for an unreadable MANIFEST or referenced SSTable.
  static Status Open(const std::string& dir, const Options& opts, std::unique_ptr<DB>* out);

  ~DB();  // calls Close if it was not called
  DB(const DB&) = delete;
  DB& operator=(const DB&) = delete;

  // Get stores a copy of the value in *value, or returns kNotFound.
  // Errors: kEmptyKey, kKeyTooLarge, kClosed, kCorrupt (bad block CRC), I/O errors.
  Status Get(std::string_view key, std::string* value);

  // Put stores key=value. Returns after the write is durable per SyncMode and visible.
  Status Put(std::string_view key, std::string_view value);

  // Delete writes a tombstone for key (no error if the key does not exist).
  Status Delete(std::string_view key);

  // Write applies b atomically (all ops or none; readers never observe a partial
  // batch). An empty batch is a no-op returning OK (or kClosed if closed). Every op
  // is validated before anything is written.
  Status Write(const Batch& b);

  // Scan returns up to limit live (non-deleted) entries in ascending key order within
  // the range. Each call observes a consistent snapshot; successive pages are not
  // mutually consistent.
  Status Scan(const ScanOptions& opts, ScanResult* out);

  // Flush rotates the active memtable (if non-empty) and blocks until it and every
  // memtable that was already immutable have been written to SSTables.
  Status Flush();

  // Compact calls Flush, then merges ALL live tables into a single sorted run (dropping
  // tombstones and shadowed versions) and blocks until it is installed. No-op with 0
  // tables. Never runs concurrently with auto-compaction.
  Status Compact();

  // Purge deletes keys and removes every copy of them, and of every value they ever had,
  // from every file the database owns. It returns OK only after the old files have been
  // unlinked, the directory fsynced and the result checked; *receipt (may be null) says
  // what was done. Keys that do not exist are fine.
  //
  // Purge is all or nothing: after a crash at any point, Open leaves either the keys as
  // they were or no trace of them. It is durable in every SyncMode. A Put of the same
  // key that commits after the purge began is kept. See docs/PURGE.md, which also lists
  // what Purge does not cover (memory, backups, blocks an SSD has remapped).
  Status Purge(const std::vector<std::string>& keys, PurgeReceipt* receipt);

  // SetBloomEnabled toggles use of bloom filters on the Get path at runtime. Filters
  // are still written for new tables. Default after Open: enabled.
  void SetBloomEnabled(bool enabled);
  bool BloomEnabled() const;

  // Stats returns a snapshot. Never fails; works after Close (last known values).
  Stats GetStats() const;

  // Close stops background work (aborting an in-progress compaction), fails stalled
  // writers with kClosed, fsyncs and closes the active WAL (in all sync modes), closes
  // tables and releases the directory lock. It does NOT flush the memtable (the WAL is
  // replayed on the next Open). After Close every method returns kClosed (except
  // GetStats/BloomEnabled/SetBloomEnabled). A second Close returns kClosed.
  Status Close();

  class Impl;

 private:
  friend struct DBTestPeer;  // tests reach Impl through it

  explicit DB(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace lsm
