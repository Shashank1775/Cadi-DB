// Purge: removing a key from every file (see docs/PURGE.md).
//
// Purge(keys) writes a mark to the WAL, flushes so the mark becomes a pending purge in the
// MANIFEST, rewrites every table that holds a marked key, waits until the old files are
// really gone and checks the result. Recovery runs the same rewrite for purges that a crash
// interrupted, so a mark that reached the disk is always carried out.

#include <algorithm>
#include <chrono>
#include <set>

#include "lsm/bloom.h"
#include "lsm/coding.h"
#include "lsm/db_impl.h"

namespace lsm {

namespace {

// Holds is true when table t has to lose its entry for p's key: it is not newer than the
// mark, and if it is the table the mark was flushed into, the entry came before the mark
// (a Put in that table was written after it).
bool MustDrop(const Table& t, const ManifestPurge& p, uint8_t kind) {
  if (t.seq > p.seq) return false;
  return !(t.seq == p.seq && kind == kKindPut);
}

}  // namespace

Status DB::Impl::RewritePending(RewriteResult* r) {
  std::vector<ManifestPurge> pending;
  {
    std::lock_guard l(manifest_mu_);
    pending = purges_;
  }
  if (pending.empty()) return Status::OK();
  std::sort(pending.begin(), pending.end(),
            [](const ManifestPurge& a, const ManifestPurge& b) { return a.key < b.key; });
  VersionPtr v;
  {
    std::lock_guard l(mu_);
    v = current_;
  }
  for (const TablePtr& t : v->tables) r->live_bytes += t->size;

  // Outputs that are not installed yet. Dropping them removes their files, so every error
  // path below cleans up by returning.
  std::vector<TablePtr> add, remove;
  struct Cleanup {
    std::vector<TablePtr>* tables;
    bool armed = true;
    ~Cleanup() {
      if (armed) {
        for (const TablePtr& t : *tables) t->obsolete.store(true);
      }
    }
  } cleanup{&add};

  for (const TablePtr& t : v->tables) {
    if (closed_flag_.load()) return Status::Closed();
    bool relevant = false, read_block = false;
    std::vector<const ManifestPurge*> hits;  // marked keys this table holds, ascending
    for (const ManifestPurge& p : pending) {
      if (t->seq > p.seq) continue;
      relevant = true;
      if (p.key < t->smallest || p.key > t->largest) continue;
      uint64_t h = BloomHash(p.key);
      if (t->has_bloom && !BloomMayContain(t->bloom, h)) continue;
      read_block = true;
      bool found = false;
      uint8_t kind = 0;
      Status s = t->Get(p.key, h, /*use_bloom=*/false, nullptr, &found, &kind, nullptr);
      if (!s.ok()) return s;
      if (found && MustDrop(*t, p, kind)) hits.push_back(&p);
    }
    if (!relevant) continue;
    r->tables_checked++;
    if (!read_block) r->tables_ruled_out++;
    if (hits.empty()) continue;

    // Copy the table without those keys. It keeps its seq and tier, so it stays where it
    // was in the shadowing order and no other key can change its value.
    std::unique_ptr<TableWriter> w;
    uint64_t num = 0;
    std::string path;
    size_t h = 0;
    int64_t scanned = 0, dropped = 0;
    std::unique_ptr<InternalIterator> it = t->NewIterator({});
    for (; it->Valid(); it->Next()) {
      if (++scanned % kCompactionCheckEvery == 0 && closed_flag_.load()) {
        if (w) w->Abort();
        return Status::Closed();
      }
      std::string_view key = it->key();
      while (h < hits.size() && std::string_view(hits[h]->key).compare(key) < 0) h++;
      if (h < hits.size() && hits[h]->key == key) {
        dropped++;
        continue;
      }
      if (!w) {
        num = AllocFileNum();
        path = SstFileName(dir_, num);
        Status s = TableWriter::Create(path, opts_.block_size, opts_.bloom_bits_per_key, &w);
        if (!s.ok()) return s;
      }
      Status s = w->Add(it->kind(), key, it->value());
      if (!s.ok()) {
        w->Abort();
        return s;
      }
    }
    Status s = it->status();
    if (s.ok() && dropped != static_cast<int64_t>(hits.size())) {
      s = Status::Corrupt("lsm: purge: table " + std::to_string(t->num) +
                          " changed while it was rewritten");
    }
    if (!s.ok()) {
      if (w) w->Abort();
      return s;
    }
    PurgedTable pt;
    pt.old_num = t->num;
    pt.tier = t->tier;
    pt.old_bytes = t->size;
    if (w) {
      int64_t size = 0;
      s = w->Finish(&size);
      if (!s.ok()) return s;
      TablePtr nt;
      s = Table::Open(path, num, &nt);
      if (!s.ok()) {
        (void)RemoveFile(path);
        return s;
      }
      nt->seq = t->seq;
      nt->tier = t->tier;
      add.push_back(std::move(nt));
      pt.new_num = num;
      pt.new_bytes = size;
    }
    remove.push_back(t);
    r->versions_removed += dropped;
    r->bytes_read += pt.old_bytes;
    r->bytes_written += pt.new_bytes;
    r->old_files.push_back(FileBaseName(t->path));
    r->rewritten.push_back(pt);
  }

  // One MANIFEST write swaps the tables and clears exactly the purges handled here, also
  // when no table needed a rewrite.
  PurgeEdit pe;
  pe.clear = pending;
  Status s;
  {
    std::lock_guard ml(manifest_mu_);
    s = InstallVersion(add, remove, pe);
  }
  if (!s.ok()) {
    // After a failed MANIFEST write the file on disk may list the new tables: keep them.
    if (!s.Is(Code::kClosed)) cleanup.armed = false;
    return s;
  }
  cleanup.armed = false;
  for (const ManifestPurge& p : pending) r->point = std::max(r->point, p.seq);
  r->handled = std::move(pending);
  return Status::OK();
}

Status DB::Impl::RemoveStrays(uint64_t below, std::vector<std::string>* removed) {
  std::vector<std::string> names;
  Status s = ListDir(dir_, &names);
  if (!s.ok()) return s;
  // The directory is listed first: a file that is live or retired now was so then, or has
  // been deleted properly since. InstallVersion retires a table before it leaves current_.
  std::set<uint64_t> live;
  {
    std::lock_guard l(mu_);
    if (!current_) return Status::Closed();
    for (const TablePtr& t : current_->tables) live.insert(t->num);
    if (mem_) live.insert(mem_->wal_num);
    for (const auto& m : imm_) live.insert(m->wal_num);
  }
  for (const std::string& name : names) {
    uint64_t num = 0;
    std::string ext;
    if (!ParseFileName(name, &num, &ext) || num >= below) continue;
    if (live.count(num) || retired_->Contains(num)) continue;
    std::string path = JoinPath(dir_, name);
    if (!FileExists(path)) continue;
    s = RemoveFile(path);
    if (!s.ok()) return s;
    Log("lsm: removed leftover file " + name);
    if (removed != nullptr) removed->push_back(name);
  }
  return Status::OK();
}

Status DB::Impl::CheckPurged(const RewriteResult& r, const std::vector<std::string>& logs) {
  auto leftover = [&](const std::string& name) { return FileExists(JoinPath(dir_, name)); };
  for (const std::string& n : r.old_files) {
    if (leftover(n)) return Status::Corrupt("lsm: purge check failed: replaced table " + n +
                                            " still exists");
  }
  for (const std::string& n : logs) {
    if (leftover(n)) {
      return Status::Corrupt("lsm: purge check failed: log " + n + " still exists");
    }
  }
  VersionPtr v;
  {
    std::lock_guard l(mu_);
    v = current_;
  }
  if (!v) return Status::Closed();
  for (const TablePtr& t : v->tables) {
    for (const ManifestPurge& p : r.handled) {
      if (t->seq > p.seq || p.key < t->smallest || p.key > t->largest) continue;
      bool found = false;
      uint8_t kind = 0;
      // The filter is skipped on purpose: this is a second opinion.
      Status s = t->Get(p.key, BloomHash(p.key), /*use_bloom=*/false, nullptr, &found, &kind,
                        nullptr);
      if (!s.ok()) return s;
      if (found && MustDrop(*t, p, kind)) {
        return Status::Corrupt("lsm: purge check failed: live table " + std::to_string(t->num) +
                               " still holds a purged key");
      }
    }
  }
  return Status::OK();
}

Status DB::Impl::Purge(const std::vector<std::string>& keys, PurgeReceipt* receipt) {
  if (closed_flag_.load()) return Status::Closed();
  if (keys.empty()) return Status::InvalidArgument("lsm: purge: no keys");
  std::vector<std::string> uniq = keys;
  for (const std::string& k : uniq) {
    if (k.empty()) return Status::EmptyKey();
    if (k.size() > kMaxKeySize) return Status::KeyTooLarge();
  }
  std::sort(uniq.begin(), uniq.end());
  uniq.erase(std::unique(uniq.begin(), uniq.end()), uniq.end());
  Batch marks;
  for (const std::string& k : uniq) marks.PurgeMark(k);
  if (marks.Size() > kMaxBatchBytes) return Status::BatchTooLarge();

  const auto start = std::chrono::steady_clock::now();
  std::lock_guard purge_lock(purge_mu_);
  if (closed_flag_.load()) return Status::Closed();
  // Whatever creates a file with a lower number is done before step 4 (the flush and the
  // compaction lock wait for it), so by then such a file is live, retired or a leftover.
  const uint64_t first_new_file = next_file_num_.load();

  // The logs that exist around the mark all hold values the purge must remove. Look before
  // and after: a log created or deleted in between is covered by one of the two.
  std::vector<std::string> logs;
  auto note_logs = [&] {
    std::lock_guard l(mu_);
    auto add = [&](const std::shared_ptr<MemTable>& m) {
      std::string n = FileBaseName(WalFileName(dir_, m->wal_num));
      if (std::find(logs.begin(), logs.end(), n) == logs.end()) logs.push_back(std::move(n));
    };
    if (mem_) add(mem_);
    for (const auto& m : imm_) add(m);
  };
  note_logs();

  // 1. Mark. The write is fsynced in every SyncMode: once it is durable, recovery finishes
  // the purge. In the modes that do not sync the directory per WAL, do it now so the
  // log's name is durable too. No compaction lock is held: a stalled writer needs the
  // compactor.
  Writer w;
  w.batch = &marks;
  w.force_sync = true;
  Status s = SubmitWrite(&w);
  if (!s.ok()) return s;
  if (opts_.sync_mode != SyncMode::kAlways) {
    s = SyncDir(dir_);
    if (!s.ok()) return s;
  }
  note_logs();

  // 2. Flush: the mark becomes a pending purge in the MANIFEST, and the logs are deleted.
  s = Flush();
  if (!s.ok()) return s;

  // 3. Rewrite the tables that hold the keys.
  RewriteResult r;
  {
    std::lock_guard cl(compact_mu_);
    if (closed_flag_.load()) return Status::Closed();
    s = RewritePending(&r);
  }
  if (!s.ok()) return s;

  // 4. Wait until the replaced tables, and any table a compaction retired earlier that a
  // slow reader still holds, are unlinked.
  if (!retired_->WaitDrained(r.point, closed_flag_)) return Status::Closed();
  if (opts_.sync_mode == SyncMode::kInterval) {
    s = SyncPending();
    if (!s.ok()) return s;
  }
  // Nothing reports a table that could not be deleted, now or in an earlier compaction, and
  // it may hold the keys. Delete it, or fail.
  std::vector<std::string> strays;
  s = RemoveStrays(first_new_file, &strays);
  if (!s.ok()) return s.WithContext("lsm: purge");

  // 5. Make the unlinks durable and look again. A log that is still the active one has
  // been created since the mark (the memtable that held the mark was rotated and flushed).
  {
    std::lock_guard l(mu_);
    if (mem_) {
      std::string active = FileBaseName(WalFileName(dir_, mem_->wal_num));
      logs.erase(std::remove(logs.begin(), logs.end(), active), logs.end());
    }
  }
  s = SyncDir(dir_);
  if (!s.ok()) return s;
  s = CheckPurged(r, logs);
  if (!s.ok()) return s;

  CounterSet::Add(ctr_.Local().purges);
  const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - start);
  Log("lsm: purged " + std::to_string(uniq.size()) + " keys: checked " +
      std::to_string(r.tables_checked) + " tables, rewrote " +
      std::to_string(r.rewritten.size()) + ", removed " + std::to_string(r.versions_removed) +
      " entries, " + std::to_string(r.bytes_read) + " bytes read, " +
      std::to_string(r.bytes_written) + " written, " + std::to_string(elapsed.count()) + " us");
  if (receipt != nullptr) {
    *receipt = PurgeReceipt{};
    receipt->keys = static_cast<int64_t>(uniq.size());
    receipt->versions_removed = r.versions_removed;
    receipt->tables_checked = r.tables_checked;
    receipt->tables_ruled_out = r.tables_ruled_out;
    receipt->rewritten = r.rewritten;
    receipt->files_removed = logs;
    receipt->files_removed.insert(receipt->files_removed.end(), r.old_files.begin(),
                                  r.old_files.end());
    for (const std::string& n : strays) {
      auto& f = receipt->files_removed;
      if (std::find(f.begin(), f.end(), n) == f.end()) f.push_back(n);
    }
    receipt->bytes_read = r.bytes_read;
    receipt->bytes_written = r.bytes_written;
    receipt->live_bytes = r.live_bytes;
    receipt->elapsed = elapsed;
  }
  return Status::OK();
}

}  // namespace lsm
