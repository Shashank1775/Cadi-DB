// The read path: point lookups and range scans.

#include "lsm/bloom.h"
#include <algorithm>

#include "lsm/coding.h"
#include "lsm/db_impl.h"

namespace lsm {

namespace {

Status ValidateKey(std::string_view key) {
  if (key.empty()) return Status::EmptyKey();
  if (key.size() > kMaxKeySize) return Status::KeyTooLarge();
  return Status::OK();
}

// FoundResult converts a found entry into Get's result: a tombstone is kNotFound.
Status FoundResult(uint8_t kind, std::string* value) {
  if (kind == kKindDelete) {
    value->clear();
    return Status::NotFound();
  }
  return Status::OK();
}

// ScanBounds returns the effective half-open range [lo, hi) of a scan: the
// intersection of [start, end) with the prefix's key range. Empty means unbounded.
void ScanBounds(const std::string& start, const std::string& end, const std::string& prefix,
                std::string* lo, std::string* hi) {
  *lo = start;
  *hi = end;
  if (!prefix.empty()) {
    if (lo->empty() || prefix.compare(*lo) > 0) *lo = prefix;
    // Successor of the prefix: the smallest key greater than every key with it, or
    // none when the prefix is all 0xFF bytes.
    std::string succ = prefix;
    while (!succ.empty() && static_cast<uint8_t>(succ.back()) == 0xFF) succ.pop_back();
    if (!succ.empty()) {
      succ.back() = static_cast<char>(static_cast<uint8_t>(succ.back()) + 1);
      if (hi->empty() || succ.compare(*hi) < 0) *hi = succ;
    }
  }
}

}  // namespace

Status DB::Impl::Get(std::string_view key, std::string* value) {
  if (closed_flag_.load()) return Status::Closed();
  Status s = ValidateKey(key);
  if (!s.ok()) return s;
  CounterSet& c = ctr_.Local();
  CounterSet::Add(c.gets);

  std::shared_ptr<const SuperVersion> sv = GetSuperVersion();
  if (!sv || !sv->mem) return Status::Closed();

  uint8_t kind = 0;
  if (sv->mem->Get(key, value, &kind)) return FoundResult(kind, value);
  for (auto it = sv->imm.rbegin(); it != sv->imm.rend(); ++it) {
    if ((*it)->Get(key, value, &kind)) return FoundResult(kind, value);
  }
  if (sv->current->tables.empty()) return Status::NotFound();

  const bool use_bloom = bloom_enabled_.load(std::memory_order_relaxed);
  const uint64_t h = BloomHash(key);
  for (const TablePtr& t : sv->current->tables) {
    bool found = false;
    s = t->Get(key, h, use_bloom, &c, &found, &kind, value);
    if (!s.ok()) return s;
    if (found) return FoundResult(kind, value);
  }
  return Status::NotFound();
}

Status DB::Impl::Scan(const ScanOptions& opts, ScanResult* out) {
  out->items.clear();
  out->has_next = false;
  out->next.clear();
  if (closed_flag_.load()) return Status::Closed();
  int limit = opts.limit;
  if (limit <= 0) limit = kDefaultScanLimit;
  if (limit > kMaxScanLimit) limit = kMaxScanLimit;
  CounterSet::Add(ctr_.Local().scans);

  std::string start, end;
  ScanBounds(opts.start, opts.end, opts.prefix, &start, &end);
  if (!start.empty() && !end.empty() && start.compare(end) >= 0) return Status::OK();

  std::shared_ptr<const SuperVersion> sv = GetSuperVersion();
  if (!sv || !sv->mem) return Status::Closed();

  // Copy at most limit+1 entries of the active memtable under its lock, so the scan
  // sees whole batches. If the copy was truncated, the scan stops at the first key
  // not copied (k): the next page picks up from there.
  std::vector<MemEntry> mem_entries;
  bool truncated = false;
  std::string k;
  sv->mem->Collect(start, end, static_cast<size_t>(limit) + 1, &mem_entries, &truncated, &k);
  if (truncated) end = k;

  std::vector<std::unique_ptr<InternalIterator>> children;
  children.reserve(1 + sv->imm.size() + sv->current->tables.size());
  children.push_back(NewSliceIterator(std::move(mem_entries)));
  for (auto it = sv->imm.rbegin(); it != sv->imm.rend(); ++it) {
    children.push_back((*it)->NewIterator(start));
  }
  // Tables are sorted by seq, then key, so the tables of one run are adjacent and in key
  // order. A run is one merge child; its tables are opened only when the scan reaches them.
  const std::vector<TablePtr>& tables = sv->current->tables;
  for (size_t i = 0; i < tables.size();) {
    std::vector<TablePtr> run;
    const uint64_t seq = tables[i]->seq;
    for (; i < tables.size() && tables[i]->seq == seq; i++) {
      const TablePtr& t = tables[i];
      bool overlaps = (end.empty() || t->smallest.compare(end) < 0) &&
                      (start.empty() || t->largest.compare(start) >= 0);
      if (overlaps) run.push_back(t);
    }
    if (!run.empty()) children.push_back(NewRunIterator(std::move(run), start));
  }
  std::unique_ptr<InternalIterator> it = NewMergeIterator(std::move(children));

  out->items.reserve(std::min(limit, 256));
  for (; it->Valid(); it->Next()) {
    std::string_view key = it->key();
    if (!end.empty() && key.compare(end) >= 0) break;
    if (static_cast<int>(out->items.size()) == limit) {
      out->has_next = true;
      out->next.assign(key);
      break;
    }
    if (it->kind() == kKindDelete) continue;
    if (!opts.prefix.empty() && key.substr(0, opts.prefix.size()) != opts.prefix) continue;
    KV kv;
    kv.key.assign(key);
    if (!opts.keys_only) kv.value.assign(it->value());
    out->items.push_back(std::move(kv));
  }
  Status s = it->status();
  (void)it->Close();
  if (!s.ok()) {
    out->items.clear();
    out->has_next = false;
    out->next.clear();
    return s;
  }
  if (!out->has_next && truncated) {
    out->has_next = true;
    out->next = k;
  }
  return Status::OK();
}

}  // namespace lsm
