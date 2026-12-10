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
        std::lock_guard ml(manifest_mu_);
        s = InstallVersion({t}, {});
      }
      if (!s.ok()) {
        t->obsolete.store(true);
        if (!s.Is(Code::kClosed)) SetBgErr(s.WithContext("lsm: flush"));
        return;
      }
      CounterSet::Add(ctr_.Local().flushes);
      Log("lsm: flushed memtable (wal " + std::to_string(m->wal_num) + ") to table " +
          std::to_string(t->num) + ": " + std::to_string(m->Count()) + " entries, " +
          std::to_string(t->size) + " bytes");
    }
    {
      std::lock_guard l(mu_);
      imm_.erase(imm_.begin());
      imm_flushed_++;
      InstallSuperVersionLocked();
    }
    bg_cv_.notify_all();
    Status s = RemoveFile(WalFileName(dir_, m->wal_num));
    if (!s.ok()) {
      SetBgErr(s);
      return;
    }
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
  std::vector<int64_t> counts = v.TierCounts();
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

// CompactTables merges inputs into one table at out_tier and installs the result. The
// caller holds compact_mu_ (and, through its version, a reference on every input). The
// output seq is the largest input seq, so shadowing order is preserved.
Status DB::Impl::CompactTables(const std::vector<TablePtr>& inputs, int out_tier,
                               bool drop_tombstones) {
  std::vector<TablePtr> sorted = inputs;
  std::stable_sort(sorted.begin(), sorted.end(),
                   [](const TablePtr& a, const TablePtr& b) { return a->seq > b->seq; });
  std::vector<std::unique_ptr<InternalIterator>> children;
  uint64_t max_seq = 0;
  for (const TablePtr& t : sorted) {
    children.push_back(t->NewIterator({}));
    max_seq = std::max(max_seq, t->seq);
  }
  std::unique_ptr<InternalIterator> it = NewMergeIterator(std::move(children));

  uint64_t num = AllocFileNum();
  std::string path = SstFileName(dir_, num);
  std::unique_ptr<TableWriter> w;
  Status s = TableWriter::Create(path, opts_.block_size, opts_.bloom_bits_per_key, &w);
  if (!s.ok()) return s;

  int64_t scanned = 0;
  for (; it->Valid(); it->Next()) {
    scanned++;
    if (scanned % kCompactionCheckEvery == 0 && closed_flag_.load()) {
      w->Abort();
      return Status::Aborted();
    }
    if (drop_tombstones && it->kind() == kKindDelete) continue;
    s = w->Add(it->kind(), it->key(), it->value());
    if (!s.ok()) {
      w->Abort();
      return s;
    }
  }
  s = it->status();
  if (!s.ok()) {
    w->Abort();
    return s;
  }

  std::vector<TablePtr> add;
  int64_t size = 0;
  if (w->EntryCount() == 0) {
    w->Abort();
  } else {
    s = w->Finish(&size);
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
  }

  {
    std::lock_guard ml(manifest_mu_);
    s = InstallVersion(add, inputs);
  }
  if (!s.ok()) {
    for (const TablePtr& t : add) t->obsolete.store(true);
    return s.Is(Code::kClosed) ? Status::Aborted() : s;
  }
  CounterSet& c = ctr_.Local();
  CounterSet::Add(c.compactions);
  CounterSet::Add(c.compaction_bytes_written, static_cast<uint64_t>(size));
  Log("lsm: compacted " + std::to_string(inputs.size()) + " tables into tier " +
      std::to_string(out_tier) + " (" + std::to_string(scanned) + " input entries scanned, " +
      std::to_string(size) + " bytes)");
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
  int out_tier = 0;
  for (const TablePtr& t : v->tables) out_tier = std::max(out_tier, t->tier);
  s = CompactTables(v->tables, out_tier, true);
  if (s.Is(Code::kAborted)) return Status::Closed();
  return s;
}

}  // namespace lsm
