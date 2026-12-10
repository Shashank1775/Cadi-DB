// The engine workload: a seeded random-order write phase over all keys, then a
// random-read phase that verifies every returned value.

#include "tools/cadibench/bench.h"

namespace cadibench {

lsm::Status RunEngine(const Config& cfg, EngineSection* out) {
  std::string dir;
  if (!NewDataDir(cfg, "engine", &dir)) return lsm::Status::IOError("create data dir in " + cfg.dir);
  struct Cleanup {
    std::string d;
    ~Cleanup() { RemoveAll(d); }
  } cleanup{dir};

  lsm::Options opts;
  opts.sync_mode = cfg.sync;
  std::unique_ptr<lsm::DB> db;
  lsm::Status s = lsm::DB::Open(dir, opts, &db);
  if (!s.ok()) return s.WithContext("open");

  std::vector<std::string> keys = MakeKeys("", cfg.n);
  ValuePool vals(cfg.seed, cfg.value_size);
  std::vector<int> perm = Perm(cfg.seed, cfg.n);

  lsm::Status first;
  out->write = RunPhase(cfg.n, cfg.c, [&](int, int64_t i) {
    int k = perm[i];
    return db->Put(keys[k], vals.Get(k));
  }, &first);
  if (!first.ok()) {
    Logf(cfg, "engine write: " + std::to_string(out->write.errors) + " errors, first: " + first.ToString());
  }

  std::vector<std::mt19937_64> rngs;
  for (int w = 0; w < cfg.c; w++) rngs.push_back(NewRng(cfg.seed, 2, w));
  std::vector<std::string> bufs(cfg.c);
  out->read = RunPhase(cfg.n, cfg.c, [&](int w, int64_t) {
    int k = Intn(rngs[w], cfg.n);
    std::string& v = bufs[w];
    lsm::Status st = db->Get(keys[k], &v);
    if (!st.ok()) return st;
    if (v != vals.Get(k)) return lsm::Status::Corrupt("key " + keys[k] + ": value mismatch");
    return lsm::Status::OK();
  }, &first);
  if (!first.ok()) {
    Logf(cfg, "engine read: " + std::to_string(out->read.errors) + " errors, first: " + first.ToString());
  }

  s = db->Close();
  if (!s.ok()) return s.WithContext("close");
  return lsm::Status::OK();
}

}  // namespace cadibench
