// DB::Impl: the engine internals behind the public DB class.
#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <semaphore>
#include <string>
#include <thread>
#include <vector>

#include "lsm/counters.h"
#include "lsm/db.h"
#include "lsm/file.h"
#include "lsm/manifest.h"
#include "lsm/memtable.h"
#include "lsm/sstable.h"
#include "lsm/wal.h"

namespace lsm {

// Internal limits.
inline constexpr size_t kMaxGroupBytes = 4 << 20;     // commit group cap: encoded payload bytes
inline constexpr size_t kMaxGroupRequests = 1024;     // commit group cap: requests
inline constexpr int64_t kCompactionCheckEvery = 1000;  // compaction checks for Close every N entries

// SanitizeOptions returns a copy of o with every default applied: memtable_size > 0,
// sync_interval > 0, bloom_bits_per_key in [1,32] or < 0 (= no filters), block_size > 0,
// tier_fanout >= 2, max_immutable_memtables >= 1, l0_stop_writes >= 1.
Options SanitizeOptions(Options o);

// CompactPick chooses the inputs for one size-tiered compaction of v: the lowest tier
// holding at least fanout runs (distinct seqs; one run may be several tables), merged
// into tier t+1. Inputs are all tables of that tier in seq descending order, and in key
// order within a run. Tombstones may be dropped only when no table in v is older than the
// smallest input seq. Returns false when no tier qualifies.
bool CompactPick(const Version& v, int fanout, std::vector<TablePtr>* inputs, int* out_tier,
                 bool* drop_tombstones);

// PurgeEdit changes the list of pending purges in the same MANIFEST write as a table edit.
struct PurgeEdit {
  std::vector<ManifestPurge> add;    // new purges; a key already pending keeps its higher seq
  std::vector<ManifestPurge> clear;  // purges that were carried out (matched by key and seq)
  // When nonzero, a pending purge whose seq is that of a removed table moves to this seq.
  // Compaction uses it: the merged output takes the place of the table that held the mark.
  uint64_t move_to = 0;
};

// SuperVersion is what a reader needs: the active memtable, the immutable memtables
// (oldest first) and the current table version. It is rebuilt whenever one of them
// changes, so a reader takes one lock and copies one pointer.
struct SuperVersion {
  std::shared_ptr<MemTable> mem;
  std::vector<std::shared_ptr<MemTable>> imm;
  VersionPtr current;
};

// Signal is a level-triggered wakeup for a background thread.
class Signal {
 public:
  void Notify();
  // Wait blocks until Notify or Stop; it returns false once stopped.
  bool Wait();
  void Stop();

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  bool pending_ = false;
  bool stopped_ = false;
};

// Writer is one queued write request (or a rotate request from Flush).
//
// A queued writer blocks on sem until the leader either finishes it (state kDone,
// status set) or hands it the lead (state kLeader). The leader signals after
// releasing mu_, so new writers can queue while followers wake up. sem.release()
// is the leader's last access to a finished Writer: the owner may destroy it as
// soon as acquire() returns.
struct Writer {
  enum State : int { kWaiting = 0, kDone = 1, kLeader = 2 };
  const Batch* batch = nullptr;
  bool rotate = false;
  bool force_sync = false;  // fsync the WAL before acknowledging, whatever the SyncMode
  std::atomic<int> state{kWaiting};
  Status status;
  std::binary_semaphore sem{0};
};

// Lock order (always acquire in this order, never the reverse):
//
//   purge_mu_ -> compact_mu_ -> manifest_mu_ -> mu_ -> sv_mu_
//
// purge_mu_ serializes Purge calls and is never held by anything else. Purge does not hold
// compact_mu_ while it submits its mark or flushes: a stalled writer needs the compactor.
//
// wal_mu_ is taken by the commit leader, the syncer and Close, never while holding mu_.
//
// sync_work_mu_ is taken before wal_mu_ (and never while holding mu_). The syncer and
// SyncPending hold it for a whole round of fsyncs on duplicate descriptors, so once
// SyncPending returns, no duplicate of a WAL that was retired before the call is open.
//
// flush_mu_ makes FlushPending single-flusher in inline mode. It is taken first, before
// manifest_mu_, and no other lock is held while waiting for it.
class DB::Impl {
 public:
  Impl(std::string dir, Options opts);
  ~Impl();

  Status Open();  // lock, recover, start threads

  Status Get(std::string_view key, std::string* value);
  Status Put(std::string_view key, std::string_view value);
  Status Delete(std::string_view key);
  Status Write(const Batch& b);
  Status Scan(const ScanOptions& opts, ScanResult* out);
  Status Flush();
  Status Compact();
  Status Purge(const std::vector<std::string>& keys, PurgeReceipt* receipt);
  void SetBloomEnabled(bool on) { bloom_enabled_.store(on); }
  bool BloomEnabled() const { return bloom_enabled_.load(); }
  Stats GetStats() const;
  Status Close();
  // PinSnapshot holds the current tables, memtables and logs of a reader (for tests).
  std::shared_ptr<const void> PinSnapshot() const { return GetSuperVersion(); }
  bool closed() const { return closed_flag_.load(); }

 private:
  friend struct DBTestPeer;

  // Recovery (docs/FORMAT.md section 6). Runs before any thread starts.
  Status Recover();

  // Purge (lsm/purge.cpp). RewritePending carries out every pending purge by rewriting the
  // tables that hold the keys. The caller holds compact_mu_, or is Recover.
  struct RewriteResult {
    std::vector<ManifestPurge> handled;  // the purges that were carried out and cleared
    uint64_t point = 0;                  // highest seq among them
    std::vector<PurgedTable> rewritten;
    std::vector<std::string> old_files;  // names of the replaced tables
    int64_t versions_removed = 0;
    int64_t tables_checked = 0;
    int64_t tables_ruled_out = 0;
    int64_t bytes_read = 0;
    int64_t bytes_written = 0;
    int64_t live_bytes = 0;
  };
  Status RewritePending(RewriteResult* r);
  // RemoveStrays deletes the tables and logs numbered below `below` that nothing uses any
  // more, and fails if it cannot. There are none unless deleting a file failed before. The
  // caller makes sure that no file with such a number is still being written.
  Status RemoveStrays(uint64_t below, std::vector<std::string>* removed);
  // CheckPurged looks at the disk once more: the replaced tables and the given logs must
  // be gone, and no live table may still hold a purged key. It never puts a key in its error.
  Status CheckPurged(const RewriteResult& r, const std::vector<std::string>& logs);
  static std::string FileBaseName(const std::string& path) {
    return path.substr(path.rfind('/') + 1);
  }

  // Write path.
  Status Submit(Writer* w);
  // SubmitWrite is Submit plus, in inline mode, the flush and compactions the write queued.
  Status SubmitWrite(Writer* w);
  Status MakeRoomForWrite(std::unique_lock<std::mutex>& l, bool force);
  Status Rotate(std::unique_lock<std::mutex>& l);
  Status WriteGroup(const std::vector<Writer*>& group, MemTable* mem);
  Writer* NextLeaderLocked();  // mu_ held; returns the writer to signal, if any
  static void SignalWriter(Writer* w, int state);

  // Background work.
  void FlusherLoop();
  void FlushPending();
  // Inline mode (Options::inline_background): the calling thread does what the flusher
  // and compactor threads would do. No locks may be held.
  void RunBackgroundInline();
  bool ImmPending() const;
  void CompactorLoop();
  Status RunAutoCompactions();
  Status CompactTables(const std::vector<TablePtr>& inputs, int out_tier, bool drop_tombstones);
  void SyncerLoop();
  Status SyncPending();  // fsyncs the work queued by rotations
  Status SyncPendingLocked();  // SyncPending with sync_work_mu_ held
  Status WriteMemTableToTable(const MemTable& mem, TablePtr* out);

  // InstallVersion applies a table-set edit; the caller holds manifest_mu_. New list =
  // current - remove + add. It writes the MANIFEST, marks removed tables obsolete and
  // swaps the current version. Returns kClosed (changing nothing) after Close.
  // pe edits the pending purges in the same MANIFEST write. If the MANIFEST write fails
  // after its rename, the file on disk may already list the new tables, so callers must
  // leave them on disk unless the status is kClosed (recovery removes orphans).
  Status InstallVersion(const std::vector<TablePtr>& add, const std::vector<TablePtr>& remove,
                        const PurgeEdit& pe = {});

  void InstallSuperVersionLocked();  // mu_ held
  std::shared_ptr<const SuperVersion> GetSuperVersion() const;
  void SetBgErr(const Status& s);
  void SetBgErrLocked(const Status& s);  // mu_ held
  void Log(const std::string& msg) const;
  uint64_t AllocFileNum() { return next_file_num_.fetch_add(1); }
  Stats GaugesLocked() const;  // mu_ held

  const std::string dir_;
  const Options opts_;
  std::unique_ptr<DirLock> lock_;

  mutable std::mutex mu_;
  std::condition_variable bg_cv_;  // stalls, flush waits, version changes, close
  std::condition_variable writers_empty_cv_;
  bool closed_ = false;
  Status bg_err_;  // sticky background / WAL error
  std::shared_ptr<MemTable> mem_;  // changed only by the commit leader (under mu_)
  std::vector<std::shared_ptr<MemTable>> imm_;  // oldest first
  uint64_t imm_pushed_ = 0;
  uint64_t imm_flushed_ = 0;
  VersionPtr current_;
  std::deque<Writer*> writers_;
  std::vector<Writer*> group_;  // reused by the leader
  Stats closed_gauges_;         // gauges captured by Close

  std::atomic<bool> closed_flag_{false};

  mutable std::mutex sv_mu_;
  std::shared_ptr<const SuperVersion> sv_;

  std::mutex purge_mu_;
  std::mutex manifest_mu_;
  std::vector<ManifestPurge> purges_;  // pending purges; guarded by manifest_mu_
  std::shared_ptr<RetiredTables> retired_ = std::make_shared<RetiredTables>();
  std::mutex compact_mu_;
  std::atomic<uint64_t> next_file_num_{1};

  std::mutex flush_mu_;      // inline mode only: one FlushPending at a time
  std::mutex sync_work_mu_;  // one round of syncer work at a time
  std::mutex wal_mu_;
  std::unique_ptr<WalWriter> wal_;
  bool wal_dirty_ = false;
  // Work handed to the syncer by a rotation in SyncMode::kInterval: duplicate
  // descriptors of retired WALs with unsynced bytes, and a pending directory fsync
  // for the new WAL's entry. Guarded by wal_mu_.
  std::vector<int> pending_sync_fds_;
  bool pending_dir_sync_ = false;

  Signal flush_signal_;
  Signal compact_signal_;
  std::mutex syncer_mu_;
  std::condition_variable syncer_cv_;
  bool stop_ = false;      // guarded by syncer_mu_
  bool sync_now_ = false;  // guarded by syncer_mu_: run the syncer before the next tick
  std::thread flusher_, compactor_, syncer_;

  std::atomic<bool> bloom_enabled_{true};
  mutable Counters ctr_;
};

}  // namespace lsm
