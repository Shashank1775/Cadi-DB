// Flushing memtables to SSTables and size-tiered compaction.

#include <algorithm>

#include "lsm/coding.h"
#include "lsm/db_impl.h"

namespace lsm {

void DB::Impl::FlusherLoop() {
  while (flush_signal_.Wait()) FlushPending();
}

// FlushPending flushes immutable memtables FIFO until none remain, an error occurs or
// the DB closes. Only the flusher removes entries from imm_, so imm_.front() stays the
// same memtable while it is being flushed. The table is installed before the memtable
// leaves imm_, so readers always find the data.
void DB::Impl::FlushPending() {
  // In inline mode any thread may get here; with a flusher thread there is only one.
  std::unique_lock<std::mutex> single(flush_mu_, std::defer_lock);
  if (opts_.inline_background) single.lock();
  for (;;) {
    std::shared_ptr<MemTable> m;
    {
      std::lock_guard l(mu_);
      if (closed_ || !bg_err_.ok() || imm_.empty()) return;
      m = imm_.front();
    }
    if (m->Count() > 0) {
      TablePtr t;
      Status s = WriteMemTableToTable(*m, &t);
      if (!s.ok()) {
        SetBgErr(s.WithContext("lsm: flush"));
        return;
      }
      {
        // The marks of this memtable become pending purges in the same MANIFEST write
        // that adds its table; the log that holds them is deleted only afterwards.
        PurgeEdit pe;
        for (const std::string& key : m->PurgeKeys()) pe.add.push_back({key, t->seq});
        std::lock_guard ml(manifest_mu_);
        s = InstallVersion({t}, {}, pe);
      }
      if (!s.ok()) {
        // After a failed MANIFEST write the new table may still be listed on disk, so it
        // stays there; recovery deletes it if it is an orphan.
        if (s.Is(Code::kClosed)) {
          t->obsolete.store(true);
        } else {
          SetBgErr(s.WithContext("lsm: flush"));
        }
        return;
      }
      CounterSet::Add(ctr_.Local().flushes);
      Log("lsm: flushed memtable (wal " + std::to_string(m->wal_num) + ") to table " +
          std::to_string(t->num) + ": " + std::to_string(m->Count()) + " entries, " +
          std::to_string(t->size) + " bytes");
    }
    // The table is installed, so readers are served either way. Delete the log before the
    // memtable leaves imm_: Flush() returns once imm_flushed_ moves, and by then the log
    // must be gone.
    Status s = RemoveFile(WalFileName(dir_, m->wal_num));
    if (!s.ok()) {
      SetBgErr(s);
      return;
    }
    {
      std::lock_guard l(mu_);
      imm_.erase(imm_.begin());
      imm_flushed_++;
      InstallSuperVersionLocked();
    }
    bg_cv_.notify_all();
    compact_signal_.Notify();
    if (closed_flag_.load()) return;
  }
}

// WriteMemTableToTable writes every entry of mem (tombstones included) to a new
// SSTable with a fresh file number, seq = file number and tier 0. It does not take
// mu_, so recovery can use it too.
Status DB::Impl::WriteMemTableToTable(const MemTable& mem, TablePtr* out) {
  uint64_t num = AllocFileNum();
  std::string path = SstFileName(dir_, num);
  std::unique_ptr<TableWriter> w;
  Status s = TableWriter::Create(path, opts_.block_size, opts_.bloom_bits_per_key, &w);
  if (!s.ok()) return s;
  std::unique_ptr<InternalIterator> it = mem.NewIterator({});
  for (; it->Valid(); it->Next()) {
    s = w->Add(it->kind(), it->key(), it->value());
    if (!s.ok()) {
      w->Abort();
      return s;
    }
  }
  if (w->EntryCount() == 0) {
    w->Abort();
    return Status::InvalidArgument("lsm: flush: memtable has no entries");
  }
  int64_t size = 0;
  s = w->Finish(&size);
  if (!s.ok()) return s;
  TablePtr t;
  s = Table::Open(path, num, &t);
  if (!s.ok()) {
    (void)RemoveFile(path);
    return s;
  }
  t->seq = num;
  t->tier = 0;
  *out = std::move(t);
  return Status::OK();
}

void DB::Impl::CompactorLoop() {
  while (compact_signal_.Wait()) {
    if (opts_.disable_auto_compaction) continue;
    Status s;
    {
      std::lock_guard cl(compact_mu_);
      s = RunAutoCompactions();
    }
    if (!s.ok() && !s.Is(Code::kAborted) && !s.Is(Code::kClosed)) {
      SetBgErr(s.WithContext("lsm: compaction"));
    }
  }
}

// RunAutoCompactions compacts the lowest qualifying tier until none qualifies. The
// caller holds compact_mu_.
Status DB::Impl::RunAutoCompactions() {
  for (;;) {
    if (closed_flag_.load()) return Status::Aborted();
    VersionPtr v;
    {
      std::lock_guard l(mu_);
      v = current_;
    }
    std::vector<TablePtr> inputs;
    int out_tier = 0;
    bool drop = false;
    if (!CompactPick(*v, opts_.tier_fanout, &inputs, &out_tier, &drop)) return Status::OK();
    Status s = CompactTables(inputs, out_tier, drop);
    if (!s.ok()) return s;
  }
}

bool CompactPick(const Version& v, int fanout, std::vector<TablePtr>* inputs, int* out_tier,
                 bool* drop_tombstones) {
  inputs->clear();
  *out_tier = 0;
  *drop_tombstones = false;
  std::vector<int64_t> counts = v.RunCounts();
  int tier = -1;
  for (size_t t = 0; t < counts.size(); t++) {
    if (counts[t] >= fanout) {
      tier = static_cast<int>(t);
      break;
    }
  }
  if (tier < 0) return false;
  uint64_t min_seq = 0;
  for (const TablePtr& t : v.tables) {
    if (t->tier != tier) continue;
    if (inputs->empty() || t->seq < min_seq) min_seq = t->seq;
    inputs->push_back(t);
  }
  bool drop = true;
  for (const TablePtr& t : v.tables) {
    if (t->seq < min_seq) {
      drop = false;
      break;
    }
  }
  *out_tier = tier + 1;
  *drop_tombstones = drop;
  return true;
}

// CompactTables merges inputs into a sorted run at out_tier and installs it. The run is
// split into tables of about opts_.max_table_bytes; all of them get the largest input seq,
// so shadowing order is preserved and the tables of one run never overlap. The caller
// holds compact_mu_ (and, through its version, a reference on every input).
Status DB::Impl::CompactTables(const std::vector<TablePtr>& inputs, int out_tier,
                               bool drop_tombstones) {
  std::vector<TablePtr> sorted = inputs;
  std::stable_sort(sorted.begin(), sorted.end(), [](const TablePtr& a, const TablePtr& b) {
    if (a->seq != b->seq) return a->seq > b->seq;
    return a->smallest < b->smallest;
  });
  // One merge child per run, newest run first.
  std::vector<std::unique_ptr<InternalIterator>> children;
  uint64_t max_seq = 0;
  for (size_t i = 0; i < sorted.size();) {
    size_t j = i;
    while (j < sorted.size() && sorted[j]->seq == sorted[i]->seq) j++;
    children.push_back(NewRunIterator({sorted.begin() + i, sorted.begin() + j}, {}));
    max_seq = std::max(max_seq, sorted[i]->seq);
    i = j;
  }
  std::unique_ptr<InternalIterator> it = NewMergeIterator(std::move(children));

  // Outputs finished so far. Dropping them removes their files, so every error path
  // below cleans up by returning.
  std::vector<TablePtr> add;
  struct Cleanup {
    std::vector<TablePtr>* tables;
    bool armed = true;
    ~Cleanup() {
      if (armed) {
        for (const TablePtr& t : *tables) t->obsolete.store(true);
      }
    }
  } cleanup{&add};

  std::unique_ptr<TableWriter> w;
  uint64_t num = 0;
  std::string path;
  int64_t size = 0;
  auto finish = [&]() -> Status {
    int64_t n = 0;
    Status s = w->Finish(&n);
    if (!s.ok()) return s;
    TablePtr t;
    s = Table::Open(path, num, &t);
    if (!s.ok()) {
      (void)RemoveFile(path);
      return s;
    }
    t->seq = max_seq;
    t->tier = out_tier;
    add.push_back(std::move(t));
    size += n;
    w.reset();
    return Status::OK();
  };

  int64_t scanned = 0;
  Status s;
  for (; it->Valid(); it->Next()) {
    scanned++;
    if (scanned % kCompactionCheckEvery == 0 && closed_flag_.load()) {
      if (w) w->Abort();
      return Status::Aborted();
    }
    if (drop_tombstones && it->kind() == kKindDelete) continue;
    if (w && w->CurrentSize() >= opts_.max_table_bytes) {
      s = finish();
      if (!s.ok()) return s;
    }
    if (!w) {
      num = AllocFileNum();
      path = SstFileName(dir_, num);
      s = TableWriter::Create(path, opts_.block_size, opts_.bloom_bits_per_key, &w);
      if (!s.ok()) return s;
    }
    s = w->Add(it->kind(), it->key(), it->value());
    if (!s.ok()) {
      w->Abort();
      return s;
    }
  }
  s = it->status();
  if (!s.ok()) {
    if (w) w->Abort();
    return s;
  }
  if (w) {
    s = finish();
    if (!s.ok()) return s;
  }

  {
    // The mark of a pending purge moves with the table that held it to the merged output.
    PurgeEdit pe;
    pe.move_to = max_seq;
    std::lock_guard ml(manifest_mu_);
    s = InstallVersion(add, inputs, pe);
  }
  if (!s.ok()) {
    if (s.Is(Code::kClosed)) return Status::Aborted();
    cleanup.armed = false;  // the MANIFEST on disk may list the outputs; recovery decides
    return s;
  }
  cleanup.armed = false;
  CounterSet& c = ctr_.Local();
  CounterSet::Add(c.compactions);
  CounterSet::Add(c.compaction_bytes_written, static_cast<uint64_t>(size));
  Log("lsm: compacted " + std::to_string(inputs.size()) + " tables into " +
      std::to_string(add.size()) + " in tier " + std::to_string(out_tier) + " (" +
      std::to_string(scanned) + " input entries scanned, " + std::to_string(size) + " bytes)");
  return Status::OK();
}

Status DB::Impl::Compact() {
  if (closed_flag_.load()) return Status::Closed();
  Status s = Flush();
  if (!s.ok()) return s;
  std::lock_guard cl(compact_mu_);
  if (closed_flag_.load()) return Status::Closed();
  VersionPtr v;
  {
    std::lock_guard l(mu_);
    v = current_;
  }
  if (!v || v->tables.empty()) return Status::OK();
  // At least tier 1: the output may be several tables, and only flushes make tier 0
  // tables, so l0_stop_writes never counts a run.
  int out_tier = 1;
  for (const TablePtr& t : v->tables) out_tier = std::max(out_tier, t->tier);
  s = CompactTables(v->tables, out_tier, true);
  if (s.Is(Code::kAborted)) return Status::Closed();
  return s;
}

}  // namespace lsm
