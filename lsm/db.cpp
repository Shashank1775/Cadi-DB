// Open, recovery, Close and Stats.

#include <algorithm>
#include <set>

#include "lsm/db_impl.h"
#include "lsm/manifest.h"

namespace lsm {

Options SanitizeOptions(Options o) {
  if (o.memtable_size <= 0) o.memtable_size = 4 << 20;
  if (o.sync_interval.count() <= 0) o.sync_interval = std::chrono::milliseconds(100);
  if (o.bloom_bits_per_key == 0) {
    o.bloom_bits_per_key = 10;
  } else if (o.bloom_bits_per_key > 32) {
    o.bloom_bits_per_key = 32;
  }
  if (o.block_size <= 0) o.block_size = 4096;
  if (o.tier_fanout <= 0) {
    o.tier_fanout = 4;
  } else if (o.tier_fanout == 1) {
    o.tier_fanout = 2;
  }
  if (o.max_immutable_memtables <= 0) o.max_immutable_memtables = 2;
  if (o.l0_stop_writes <= 0) o.l0_stop_writes = 12;
  if (o.max_table_bytes <= 0) o.max_table_bytes = 32 << 20;
  return o;
}

// Signal

void Signal::Notify() {
  {
    std::lock_guard l(mu_);
    pending_ = true;
  }
  cv_.notify_one();
}

bool Signal::Wait() {
  std::unique_lock l(mu_);
  cv_.wait(l, [&] { return pending_ || stopped_; });
  pending_ = false;
  return !stopped_;
}

void Signal::Stop() {
  {
    std::lock_guard l(mu_);
    stopped_ = true;
  }
  cv_.notify_all();
}

// DB (public wrapper)

DB::DB(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

DB::~DB() {
  if (impl_ && !impl_->closed()) (void)impl_->Close();
}

Status DB::Open(const std::string& dir, const Options& opts, std::unique_ptr<DB>* out) {
  auto impl = std::make_unique<Impl>(dir, SanitizeOptions(opts));
  Status s = impl->Open();
  if (!s.ok()) return s;
  out->reset(new DB(std::move(impl)));
  return Status::OK();
}

Status DB::Get(std::string_view key, std::string* value) { return impl_->Get(key, value); }
Status DB::Put(std::string_view key, std::string_view value) { return impl_->Put(key, value); }
Status DB::Delete(std::string_view key) { return impl_->Delete(key); }
Status DB::Write(const Batch& b) { return impl_->Write(b); }
Status DB::Scan(const ScanOptions& opts, ScanResult* out) { return impl_->Scan(opts, out); }
Status DB::Flush() { return impl_->Flush(); }
Status DB::Compact() { return impl_->Compact(); }
Status DB::Purge(const std::vector<std::string>& keys, PurgeReceipt* receipt) {
  return impl_->Purge(keys, receipt);
}
void DB::SetBloomEnabled(bool enabled) { impl_->SetBloomEnabled(enabled); }
bool DB::BloomEnabled() const { return impl_->BloomEnabled(); }
Stats DB::GetStats() const { return impl_->GetStats(); }
Status DB::Close() { return impl_->Close(); }

// Impl

DB::Impl::Impl(std::string dir, Options opts) : dir_(std::move(dir)), opts_(std::move(opts)) {}

DB::Impl::~Impl() {
  // Close joins the threads; this only matters if Open failed half way.
  flush_signal_.Stop();
  compact_signal_.Stop();
  {
    std::lock_guard l(syncer_mu_);
    stop_ = true;
  }
  syncer_cv_.notify_all();
  for (std::thread* t : {&flusher_, &compactor_, &syncer_}) {
    if (t->joinable()) t->join();
  }
}

void DB::Impl::Log(const std::string& msg) const {
  if (opts_.logger) opts_.logger(msg);
}

Status DB::Impl::Open() {
  if (opts_.inline_background && opts_.sync_mode == SyncMode::kInterval) {
    return Status::InvalidArgument("inline_background cannot be combined with SyncMode::kInterval");
  }
  Status s = CreateDirAll(dir_);
  if (!s.ok()) return s;
  s = DirLock::Acquire(dir_, &lock_);
  if (!s.ok()) return s;
  s = Recover();
  if (!s.ok()) {
    if (wal_) (void)wal_->Close();
    wal_.reset();
    current_.reset();
    sv_.reset();
    mem_.reset();
    lock_.reset();
    return s;
  }
  if (opts_.inline_background) {
    RunBackgroundInline();
    return Status::OK();
  }
  flusher_ = std::thread([this] { FlusherLoop(); });
  compactor_ = std::thread([this] { CompactorLoop(); });
  if (opts_.sync_mode == SyncMode::kInterval) {
    syncer_ = std::thread([this] { SyncerLoop(); });
  }
  compact_signal_.Notify();
  return Status::OK();
}

Status DB::Impl::Recover() {
  Status s = RemoveFile(JoinPath(dir_, kManifestTmpFileName));
  if (!s.ok()) return s;

  Manifest mf;
  bool found = false;
  s = ReadManifest(dir_, &mf, &found);
  if (!s.ok()) return s;

  std::vector<TablePtr> tables;
  std::set<uint64_t> in_manifest;
  uint64_t manifest_next = 0;
  if (found) {
    manifest_next = mf.next_file_num;
    {
      std::lock_guard m(manifest_mu_);
      purges_ = mf.purges;
    }
    for (const ManifestTable& mt : mf.tables) {
      TablePtr t;
      s = Table::Open(SstFileName(dir_, mt.num), mt.num, &t);
      if (!s.ok()) {
        if (!s.Is(Code::kCorrupt)) {
          s = Status::Corrupt("table " + std::to_string(mt.num) + ": " + s.ToString());
        }
        return s;
      }
      t->seq = mt.seq;
      t->tier = mt.tier;
      tables.push_back(t);
      in_manifest.insert(mt.num);
    }
  }
  {
    std::lock_guard l(mu_);
    current_ = MakeVersion(std::move(tables));
  }

  std::vector<std::string> names;
  s = ListDir(dir_, &names);
  if (!s.ok()) return s;
  uint64_t highest = in_manifest.empty() ? 0 : *in_manifest.rbegin();
  std::vector<uint64_t> log_nums;
  for (const std::string& name : names) {
    uint64_t num;
    std::string ext;
    if (!ParseFileName(name, &num, &ext)) continue;
    highest = std::max(highest, num);
    if (ext == kSstExt) {
      if (!in_manifest.count(num)) {
        Log("lsm: removing orphan table " + name);
        s = RemoveFile(JoinPath(dir_, name));
        if (!s.ok()) return s;
      }
    } else {
      log_nums.push_back(num);
    }
  }
  next_file_num_.store(std::max({manifest_next, highest + 1, uint64_t{1}}));

  std::sort(log_nums.begin(), log_nums.end());
  MemTable mem;
  for (uint64_t num : log_nums) {
    std::string path = WalFileName(dir_, num);
    int n = 0;
    s = ReplayWal(path, [&](std::string_view p) { return mem.Apply(p); }, &n);
    if (!s.ok()) return s;
    Log("lsm: replayed " + std::to_string(n) + " records from " + FileBaseName(path));
  }

  if (mem.Count() > 0) {
    TablePtr t;
    s = WriteMemTableToTable(mem, &t);
    if (!s.ok()) return s;
    {
      // The table and the pending purges go into one MANIFEST write, before the logs that
      // hold the marked values are deleted.
      PurgeEdit pe;
      for (const std::string& key : mem.PurgeKeys()) pe.add.push_back({key, t->seq});
      std::lock_guard m(manifest_mu_);
      s = InstallVersion({t}, {}, pe);
    }
    if (!s.ok()) {
      if (s.Is(Code::kClosed)) t->obsolete.store(true);
      return s;
    }
    CounterSet::Add(ctr_.Local().flushes);
  }

  for (uint64_t num : log_nums) {
    s = RemoveFile(WalFileName(dir_, num));
    if (!s.ok()) return s;
  }

  uint64_t num = AllocFileNum();
  s = WalWriter::Create(dir_, num, &wal_);
  if (!s.ok()) return s;
  {
    std::lock_guard l(mu_);
    mem_ = std::make_shared<MemTable>();
    mem_->wal_num = num;
    InstallSuperVersionLocked();
  }
  // Finish every purge that was pending in the MANIFEST or came from the logs, before any
  // thread starts. The rewrite unlinks the old tables as soon as it lets go of them.
  {
    RewriteResult r;
    s = RewritePending(&r);
    if (s.ok() && !r.handled.empty()) s = RemoveStrays(next_file_num_.load(), nullptr);
    if (!s.ok()) return s;
  }
  // This MANIFEST write ends with a directory fsync, which makes the unlinks above (and
  // those of the old logs) durable, so nothing can come back once Open returns.
  std::lock_guard m(manifest_mu_);
  return InstallVersion({}, {});
}

Status DB::Impl::Close() {
  {
    std::unique_lock l(mu_);
    if (closed_) return Status::Closed();
    closed_ = true;
    closed_flag_.store(true);
    bg_cv_.notify_all();
    retired_->Wake();
    // Queued writers fail one after another once they reach the front.
    writers_empty_cv_.wait(l, [&] { return writers_.empty(); });
  }

  flush_signal_.Stop();
  compact_signal_.Stop();
  {
    std::lock_guard l(syncer_mu_);
    stop_ = true;
  }
  syncer_cv_.notify_all();
  for (std::thread* t : {&flusher_, &compactor_, &syncer_}) {
    if (t->joinable()) t->join();
  }
  // Inline mode has no threads to join: wait for a flush that another caller is running.
  // Later ones see closed_ and return at once.
  if (opts_.inline_background) std::lock_guard fl(flush_mu_);

  // Wait for a manual Compact to notice the close and back out.
  std::lock_guard cl(compact_mu_);
  std::lock_guard ml(manifest_mu_);

  Status result = SyncPending();
  {
    std::lock_guard wl(wal_mu_);
    if (wal_) {
      Status s = wal_->Flush();
      Status ss = wal_->Sync();
      CounterSet::Add(ctr_.Local().wal_syncs);
      Status cs = wal_->Close();
      for (const Status& x : {s, ss, cs}) {
        if (!x.ok() && result.ok()) result = x;
      }
      wal_.reset();
    }
  }

  std::shared_ptr<const SuperVersion> old_sv;
  {
    std::lock_guard l(mu_);
    closed_gauges_ = GaugesLocked();
    current_.reset();
    mem_.reset();
    imm_.clear();
    std::lock_guard sl(sv_mu_);
    old_sv = std::move(sv_);
  }
  old_sv.reset();  // closes table files no reader is using
  lock_.reset();
  return result;
}

Stats DB::Impl::GaugesLocked() const {
  Stats s;
  if (closed_ && !mem_) return closed_gauges_;
  s.memtable_bytes = mem_ ? mem_->ApproxSize() : 0;
  s.memtable_entries = mem_ ? mem_->Count() : 0;
  s.immutable_memtables = static_cast<int64_t>(imm_.size());
  if (current_) {
    s.tables = static_cast<int64_t>(current_->tables.size());
    s.tables_per_tier = current_->TierCounts();
    for (const TablePtr& t : current_->tables) {
      s.table_bytes += t->size;
      s.table_entries += t->entry_count;
    }
  }
  return s;
}

Stats DB::Impl::GetStats() const {
  Stats s;
  {
    std::lock_guard l(mu_);
    s = GaugesLocked();
  }
  s.next_file_num = next_file_num_.load();
  s.bloom_enabled = bloom_enabled_.load();
  s.sync_mode = SyncModeName(opts_.sync_mode);
  s.auto_compaction = !opts_.disable_auto_compaction;

  CounterSet c;
  ctr_.Sum(&c);
  auto ld = [](const std::atomic<uint64_t>& a) { return a.load(std::memory_order_relaxed); };
  s.gets = ld(c.gets);
  s.puts = ld(c.puts);
  s.deletes = ld(c.deletes);
  s.batches = ld(c.batches);
  s.scans = ld(c.scans);
  s.write_groups = ld(c.write_groups);
  s.wal_syncs = ld(c.wal_syncs);
  s.wal_bytes = ld(c.wal_bytes);
  s.write_stalls = ld(c.write_stalls);
  s.flushes = ld(c.flushes);
  s.compactions = ld(c.compactions);
  s.compaction_bytes_written = ld(c.compaction_bytes_written);
  s.table_probes = ld(c.table_probes);
  s.bloom_checks = ld(c.bloom_checks);
  s.bloom_negatives = ld(c.bloom_negatives);
  s.bloom_false_positives = ld(c.bloom_false_positives);
  s.table_block_reads = ld(c.table_block_reads);
  s.purges = ld(c.purges);
  return s;
}

// Versions

void DB::Impl::InstallSuperVersionLocked() {
  auto sv = std::make_shared<SuperVersion>();
  sv->mem = mem_;
  sv->imm = imm_;
  sv->current = current_;
  std::shared_ptr<const SuperVersion> old;
  {
    std::lock_guard l(sv_mu_);
    old = std::move(sv_);
    sv_ = std::move(sv);
  }
  // old is released here, outside sv_mu_.
}

std::shared_ptr<const SuperVersion> DB::Impl::GetSuperVersion() const {
  std::lock_guard l(sv_mu_);
  return sv_;
}

Status DB::Impl::InstallVersion(const std::vector<TablePtr>& add,
                                const std::vector<TablePtr>& remove, const PurgeEdit& pe) {
  if (closed_flag_.load()) return Status::Closed();
  VersionPtr old;
  {
    std::lock_guard l(mu_);
    old = current_;
  }
  std::vector<TablePtr> list;
  if (old) {
    for (const TablePtr& t : old->tables) {
      if (std::find(remove.begin(), remove.end(), t) == remove.end()) list.push_back(t);
    }
  }
  list.insert(list.end(), add.begin(), add.end());
  VersionPtr nv = MakeVersion(std::move(list));

  // Pending purges: clear the finished ones, add the new ones (one entry per key, the
  // highest seq wins), then move those whose table is being merged away.
  std::vector<ManifestPurge> purges = purges_;
  for (const ManifestPurge& c : pe.clear) {
    purges.erase(std::remove(purges.begin(), purges.end(), c), purges.end());
  }
  for (const ManifestPurge& a : pe.add) {
    auto it = std::find_if(purges.begin(), purges.end(),
                           [&](const ManifestPurge& p) { return p.key == a.key; });
    if (it == purges.end()) {
      purges.push_back(a);
    } else {
      it->seq = std::max(it->seq, a.seq);
    }
  }
  if (pe.move_to != 0) {
    for (ManifestPurge& p : purges) {
      for (const TablePtr& t : remove) {
        if (t->seq == p.seq) {
          p.seq = pe.move_to;
          break;
        }
      }
    }
  }
  std::sort(purges.begin(), purges.end(),
            [](const ManifestPurge& a, const ManifestPurge& b) { return a.key < b.key; });

  Manifest mf;
  mf.next_file_num = next_file_num_.load();
  for (const TablePtr& t : nv->tables) mf.tables.push_back({t->num, t->seq, t->tier});
  mf.purges = purges;
  Status s = WriteManifest(dir_, mf);
  if (!s.ok()) return s;
  purges_ = std::move(purges);
  for (const TablePtr& t : remove) {
    t->retired = retired_;
    retired_->Add(t->num, t->seq);
    t->obsolete.store(true);
  }
  {
    std::lock_guard l(mu_);
    current_ = nv;
    InstallSuperVersionLocked();
  }
  bg_cv_.notify_all();
  return Status::OK();
}

void DB::Impl::SetBgErr(const Status& s) {
  if (s.ok()) return;
  {
    std::lock_guard l(mu_);
    if (bg_err_.ok()) bg_err_ = s;
  }
  bg_cv_.notify_all();
  Log("lsm: background error: " + s.ToString());
}

void DB::Impl::SetBgErrLocked(const Status& s) {
  if (s.ok()) return;
  if (bg_err_.ok()) bg_err_ = s;
  bg_cv_.notify_all();
  Log("lsm: background error: " + s.ToString());
}

}  // namespace lsm
