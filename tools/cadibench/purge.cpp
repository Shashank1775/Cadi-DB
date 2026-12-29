// The purge workload: what it costs to remove keys for good, Purge against Delete followed by
// a full Compact.
//
// The database is loaded once with inline compaction, so it ends up with the same shape on
// every run with the same flags. Each measurement that needs that starting state works on its
// own copy of the data directory. Auto-compaction is off while measuring, so nothing else
// runs during a timed call.

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <unordered_set>

#include "tools/cadibench/bench.h"

namespace cadibench {

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using std::chrono::nanoseconds;

constexpr int kLoadBatch = 1000;
constexpr int kIntactSample = 1000;  // untouched keys read back after each measurement

lsm::Options MeasureOptions(const Config& cfg) {
  lsm::Options o;
  o.sync_mode = cfg.sync;
  o.disable_auto_compaction = true;
  return o;
}

lsm::Status Load(const Config& cfg, const std::string& dir, const ValuePool& vals,
                 PurgeSection* out) {
  lsm::Options o;
  o.sync_mode = lsm::SyncMode::kNever;
  o.inline_background = true;
  std::unique_ptr<lsm::DB> db;
  lsm::Status s = lsm::DB::Open(dir, o, &db);
  if (!s.ok()) return s;
  std::vector<int> perm = Perm(cfg.seed, cfg.n);
  lsm::Batch b;
  for (int i = 0; i < cfg.n; i++) {
    b.Put(KeyName(perm[i]), vals.Get(perm[i]));
    if (b.Len() == kLoadBatch || i == cfg.n - 1) {
      s = db->Write(b);
      if (!s.ok()) return s;
      b.Reset();
    }
  }
  s = db->Flush();
  if (!s.ok()) return s;
  lsm::Stats st = db->GetStats();
  out->keys = cfg.n;
  out->value_size = cfg.value_size;
  out->tables = st.tables;
  out->table_bytes = st.table_bytes;
  out->tables_per_tier = st.tables_per_tier;
  return db->Close();
}

// Copy is a fresh copy of the loaded database, removed when it goes out of scope. The copied
// files are fsynced so that their writeback does not run during the measurement.
class Copy {
 public:
  ~Copy() {
    if (!dir_.empty()) RemoveAll(dir_);
  }
  lsm::Status Make(const Config& cfg, const std::string& from) {
    if (!NewDataDir(cfg, "purge-copy", &dir_)) {
      return lsm::Status::IOError("create data dir in " + cfg.dir);
    }
    std::error_code ec;
    for (fs::directory_iterator it(from, ec), end; !ec && it != end; it.increment(ec)) {
      fs::path to = fs::path(dir_) / it->path().filename();
      fs::copy_file(it->path(), to, ec);
      if (ec) break;
      int fd = ::open(to.c_str(), O_RDONLY);
      if (fd < 0 || ::fsync(fd) != 0) {
        lsm::Status s = lsm::Status::FromErrno("fsync copy", errno);
        if (fd >= 0) ::close(fd);
        return s;
      }
      ::close(fd);
    }
    if (ec) return lsm::Status::IOError("copy database: " + ec.message());
    return lsm::DB::Open(dir_, MeasureOptions(cfg), &db);
  }
  const std::string& dir() const { return dir_; }
  std::unique_ptr<lsm::DB> db;

 private:
  std::string dir_;
};

// Samples collects one entry per measured call.
struct Samples {
  std::vector<nanoseconds> times;
  std::vector<nanoseconds> sorted;
  std::vector<int64_t> read, written, tables;
  int64_t errors = 0;

  void Add(nanoseconds t, int64_t bytes_read, int64_t bytes_written, int64_t rewritten) {
    times.push_back(t);
    read.push_back(bytes_read);
    written.push_back(bytes_written);
    tables.push_back(rewritten);
  }

  PurgeRun Summary(int64_t keys_per_call) {
    PurgeRun r;
    r.calls = static_cast<int64_t>(times.size());
    r.keys_per_call = keys_per_call;
    r.errors = errors;
    if (times.empty()) return r;
    auto ms = [](nanoseconds d) { return static_cast<double>(d.count()) / 1e6; };
    auto median = [](std::vector<int64_t> v) {
      std::sort(v.begin(), v.end());
      return v[(v.size() - 1) / 2];
    };
    std::sort(times.begin(), times.end());
    r.median_ms = ms(Percentile(times, 50));
    r.p95_ms = ms(Percentile(times, 95));
    for (nanoseconds t : times) r.total_ms += ms(t);
    r.median_bytes_read = median(read);
    r.median_bytes_written = median(written);
    r.median_tables_rewritten = median(tables);
    for (int64_t b : written) r.total_bytes_written += b;
    return r;
  }
};

void Report1(const Config& cfg, Samples* s, const std::string& what) {
  s->errors++;
  Logf(cfg, "purge: " + what);
}

// CheckKeys reads the database: every removed key must be gone and a sample of the others
// must still have its value.
void CheckKeys(const Config& cfg, lsm::DB* db, const ValuePool& vals,
               const std::vector<int>& removed, Samples* s) {
  std::unordered_set<int> gone(removed.begin(), removed.end());
  std::string v;
  for (int k : removed) {
    lsm::Status st = db->Get(KeyName(k), &v);
    if (!st.Is(lsm::Code::kNotFound)) Report1(cfg, s, "removed key " + KeyName(k) + " is not gone");
  }
  std::mt19937_64 rng = NewRng(cfg.seed, 40, static_cast<int>(removed.size()));
  for (int i = 0; i < kIntactSample; i++) {
    int k = Intn(rng, cfg.n);
    if (gone.count(k)) continue;
    lsm::Status st = db->Get(KeyName(k), &v);
    if (!st.ok() || v != vals.Get(k)) Report1(cfg, s, "key " + KeyName(k) + " was damaged");
  }
}

// CheckFiles reads the raw bytes of every file and looks for the removed keys.
void CheckFiles(const Config& cfg, const std::string& dir, const std::vector<int>& removed,
                Samples* s) {
  std::unordered_set<std::string> names;
  for (int k : removed) names.insert(KeyName(k));
  const size_t len = KeyName(0).size();
  std::string data;
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    std::ifstream f(it->path(), std::ios::binary);
    data.resize(it->file_size(ec));
    if (ec || !f.read(data.data(), static_cast<std::streamsize>(data.size()))) {
      Report1(cfg, s, "cannot read " + it->path().filename().string());
      continue;
    }
    for (size_t at = data.find("key"); at != std::string::npos; at = data.find("key", at + 1)) {
      if (names.count(data.substr(at, len))) {
        Report1(cfg, s, "a removed key is still in " + it->path().filename().string());
        break;
      }
    }
  }
  if (ec) Report1(cfg, s, "list " + dir + ": " + ec.message());
}

// PurgeOnce times one Purge call and records its receipt.
void PurgeOnce(const Config& cfg, lsm::DB* db, const std::vector<int>& keys, Samples* s) {
  std::vector<std::string> names;
  for (int k : keys) names.push_back(KeyName(k));
  lsm::PurgeReceipt r;
  auto t0 = Clock::now();
  lsm::Status st = db->Purge(names, &r);
  auto t = std::chrono::duration_cast<nanoseconds>(Clock::now() - t0);
  if (!st.ok()) Report1(cfg, s, st.ToString());
  s->Add(t, r.bytes_read, r.bytes_written, static_cast<int64_t>(r.rewritten.size()));
}

}  // namespace

lsm::Status RunPurge(const Config& cfg, PurgeSection* out) {
  const int batch = std::clamp(cfg.n / 10, 1, kPurgeBatchKeys);
  const int single_runs = std::min(kPurgeOneRuns, cfg.n);
  if (cfg.n < batch * kPurgeBatchRuns) {
    return lsm::Status::InvalidArgument("purge needs -n >= " + std::to_string(kPurgeBatchRuns));
  }
  std::string base;
  if (!NewDataDir(cfg, "purge-base", &base)) {
    return lsm::Status::IOError("create data dir in " + cfg.dir);
  }
  struct Cleanup {
    std::string d;
    ~Cleanup() { RemoveAll(d); }
  } cleanup{base};

  ValuePool vals(cfg.seed, cfg.value_size);
  Logf(cfg, "purge: loading " + std::to_string(cfg.n) + " keys");
  lsm::Status s = Load(cfg, base, vals, out);
  if (!s.ok()) return s.WithContext("load");

  // All the phases draw their keys from one permutation, so they are comparable.
  const std::vector<int> order = Perm(cfg.seed + 1, cfg.n);
  auto slice = [&](int from, int count) {
    return std::vector<int>(order.begin() + from, order.begin() + from + count);
  };

  Logf(cfg, "purge: delete + compact");
  Samples compact;
  for (int i = 0; i < std::min(kCompactRuns, cfg.n); i++) {
    Copy c;
    s = c.Make(cfg, base);
    if (!s.ok()) return s;
    lsm::Stats before = c.db->GetStats();
    auto t0 = Clock::now();
    lsm::Status st = c.db->Delete(KeyName(order[i]));
    if (st.ok()) st = c.db->Compact();
    auto t = std::chrono::duration_cast<nanoseconds>(Clock::now() - t0);
    if (!st.ok()) Report1(cfg, &compact, st.ToString());
    lsm::Stats after = c.db->GetStats();
    // The compaction also reads the small table holding the tombstone.
    compact.Add(t, before.table_bytes,
                static_cast<int64_t>(after.compaction_bytes_written -
                                     before.compaction_bytes_written),
                before.tables);
    CheckKeys(cfg, c.db.get(), vals, slice(i, 1), &compact);
    CheckFiles(cfg, c.dir(), slice(i, 1), &compact);
  }
  out->delete_compact = compact.Summary(1);

  // One database for all the single purges: a purge leaves every table where it was, so
  // each one starts from the same shape.
  Logf(cfg, "purge: one key at a time");
  Samples one;
  {
    Copy c;
    s = c.Make(cfg, base);
    if (!s.ok()) return s;
    for (int i = 0; i < single_runs; i++) PurgeOnce(cfg, c.db.get(), slice(i, 1), &one);
    CheckKeys(cfg, c.db.get(), vals, slice(0, single_runs), &one);
    CheckFiles(cfg, c.dir(), slice(0, single_runs), &one);
  }
  out->purge_one = one.Summary(1);

  Logf(cfg, "purge: " + std::to_string(batch) + " keys in one call");
  Samples many;
  for (int i = 0; i < kPurgeBatchRuns; i++) {
    Copy c;
    s = c.Make(cfg, base);
    if (!s.ok()) return s;
    PurgeOnce(cfg, c.db.get(), slice(i * batch, batch), &many);
    CheckKeys(cfg, c.db.get(), vals, slice(i * batch, batch), &many);
    CheckFiles(cfg, c.dir(), slice(i * batch, batch), &many);
  }
  out->purge_batch = many.Summary(batch);

  Logf(cfg, "purge: " + std::to_string(batch) + " keys one call at a time");
  Samples each;
  {
    Copy c;
    s = c.Make(cfg, base);
    if (!s.ok()) return s;
    for (int i = 0; i < batch; i++) PurgeOnce(cfg, c.db.get(), slice(i, 1), &each);
    CheckKeys(cfg, c.db.get(), vals, slice(0, batch), &each);
    CheckFiles(cfg, c.dir(), slice(0, batch), &each);
  }
  out->purge_each = each.Summary(1);
  return lsm::Status::OK();
}

}  // namespace cadibench
