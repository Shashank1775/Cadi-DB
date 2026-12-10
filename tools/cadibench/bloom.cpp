// The bloom workload: build -tables overlapping tier-0 SSTables holding the even
// key indices, then measure point lookups of absent (odd) and present (even) keys
// with bloom filters disabled and enabled.

#include "tools/cadibench/bench.h"

namespace cadibench {

namespace {

// BloomKind is one lookup kind. Off and on runs share timed_salt so they see the
// same key sequences.
struct BloomKind {
  std::string name;
  int64_t warm_salt, timed_salt;
  std::function<lsm::Status(int worker, int k)> lookup;
};

Phase Lookups(const Config& cfg, int lookups, int64_t salt, const BloomKind& kind, lsm::Status* first) {
  int c = std::max(cfg.c, 1);
  std::vector<std::mt19937_64> rngs;
  for (int w = 0; w < c; w++) rngs.push_back(NewRng(cfg.seed, salt, w));
  return RunPhase(lookups, c, [&](int w, int64_t) { return kind.lookup(w, Intn(rngs[w], cfg.n)); }, first);
}

BloomRun RunOnce(lsm::DB* db, const Config& cfg, int lookups, const BloomKind& kind, bool enabled) {
  db->SetBloomEnabled(enabled);
  lsm::Status first;
  (void)Lookups(cfg, lookups, kind.warm_salt, kind, &first);  // untimed warm-up
  lsm::Stats before = db->GetStats();
  BloomRun r;
  r.phase = Lookups(cfg, lookups, kind.timed_salt, kind, &first);
  lsm::Stats after = db->GetStats();
  if (!first.ok()) {
    Logf(cfg, "bloom " + kind.name + "/" + (enabled ? "on" : "off") + ": " + std::to_string(r.phase.errors) +
                  " errors, first: " + first.ToString());
  }
  r.block_reads_per_lookup =
      static_cast<double>(after.table_block_reads - before.table_block_reads) / static_cast<double>(lookups);
  r.bloom_checks = after.bloom_checks - before.bloom_checks;
  r.bloom_negatives = after.bloom_negatives - before.bloom_negatives;
  r.false_positives = after.bloom_false_positives - before.bloom_false_positives;
  return r;
}

BloomPair Measure(lsm::DB* db, const Config& cfg, int lookups, const BloomKind& kind) {
  BloomPair p;
  p.off = RunOnce(db, cfg, lookups, kind, false);
  p.on = RunOnce(db, cfg, lookups, kind, true);
  p.speedup = p.off.phase.ops_per_sec == 0 ? 0 : p.on.phase.ops_per_sec / p.off.phase.ops_per_sec;
  return p;
}

// Build inserts present[j] = vals.Get(j) for every j in a seeded random order,
// split into cfg.tables chunks with a Flush after each, so each chunk becomes one
// SSTable. Not timed.
lsm::Status Build(lsm::DB* db, const Config& cfg, const std::vector<std::string>& present, const ValuePool& vals) {
  const int n = static_cast<int>(present.size());
  std::vector<int> perm = Perm(cfg.seed, n);
  lsm::Batch b;
  for (int t = 0; t < cfg.tables; t++) {
    int64_t lo = static_cast<int64_t>(t) * n / cfg.tables, hi = static_cast<int64_t>(t + 1) * n / cfg.tables;
    for (int64_t i = lo; i < hi; i++) {
      int j = perm[i];
      b.Put(present[j], vals.Get(j));
      if (b.Len() >= kBloomBatchOps) {
        lsm::Status s = db->Write(b);
        if (!s.ok()) return s;
        b.Reset();
      }
    }
    if (b.Len() > 0) {
      lsm::Status s = db->Write(b);
      if (!s.ok()) return s;
      b.Reset();
    }
    lsm::Status s = db->Flush();
    if (!s.ok()) return s;
  }
  return lsm::Status::OK();
}

}  // namespace

lsm::Status RunBloom(const Config& cfg, BloomSection* out) {
  const int n = cfg.n;
  const int lookups = std::max(n / 2, 1000);
  std::string dir;
  if (!NewDataDir(cfg, "bloom", &dir)) return lsm::Status::IOError("data dir: create in " + cfg.dir);
  struct Cleanup {
    std::string d;
    ~Cleanup() { RemoveAll(d); }
  } cleanup{dir};

  lsm::Options opts;
  opts.disable_auto_compaction = true;
  opts.memtable_size = 256 << 20;
  opts.sync_mode = lsm::SyncMode::kNever;
  std::unique_ptr<lsm::DB> db;
  lsm::Status s = lsm::DB::Open(dir, opts, &db);
  if (!s.ok()) return s.WithContext("open");

  std::vector<std::string> present(n), absent(n);
  for (int i = 0; i < n; i++) {
    present[i] = KeyName(2 * static_cast<int64_t>(i));
    absent[i] = KeyName(2 * static_cast<int64_t>(i) + 1);
  }
  ValuePool vals(cfg.seed, cfg.value_size);
  s = Build(db.get(), cfg, present, vals);
  if (!s.ok()) {
    (void)db->Close();
    return s.WithContext("build");
  }

  std::vector<std::string> bufs(std::max(cfg.c, 1));
  BloomKind negative{"negative", 20, 21, [&](int w, int k) {
                       lsm::Status st = db->Get(absent[k], &bufs[w]);
                       if (st.Is(lsm::Code::kNotFound)) return lsm::Status::OK();
                       if (st.ok()) return lsm::Status::Corrupt("negative lookup " + absent[k] + ": unexpectedly found");
                       return st;
                     }};
  BloomKind positive{"positive", 30, 31, [&](int w, int k) {
                       lsm::Status st = db->Get(present[k], &bufs[w]);
                       if (!st.ok()) return st;
                       if (bufs[w] != vals.Get(k)) {
                         return lsm::Status::Corrupt("positive lookup " + present[k] + ": value mismatch");
                       }
                       return lsm::Status::OK();
                     }};

  out->keys = n;
  out->tables = db->GetStats().tables;
  out->lookups = lookups;
  out->negative = Measure(db.get(), cfg, lookups, negative);
  out->positive = Measure(db.get(), cfg, lookups, positive);

  s = db->Close();
  if (!s.ok()) return s.WithContext("close");
  return lsm::Status::OK();
}

}  // namespace cadibench
