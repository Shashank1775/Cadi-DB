// cadibench: benchmarks for the Cadi DB engine, HTTP server, bloom filters and purge.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <ostream>
#include <random>
#include <string>
#include <vector>

#include "lsm/db.h"
#include "lsm/status.h"

namespace cadibench {

// Defaults.
inline constexpr int kDefaultN = 200000;
inline constexpr int kQuickN = 20000;
inline constexpr int kDefaultC = 8;
inline constexpr int kDefaultValueSize = 100;
inline constexpr char kDefaultSync[] = "interval";
inline constexpr int kDefaultTables = 16;
inline constexpr int64_t kDefaultSeed = 1;
inline constexpr int kReportVersion = 1;
inline constexpr int kValuePoolSize = 1024;  // distinct pre-generated random values
inline constexpr char kInProcessLabel[] = "in-process";
inline constexpr int kBloomBatchOps = 1000;  // puts per batch while building bloom tables

// The purge workload defaults to more, larger values: about 1 GiB of tables.
inline constexpr int kPurgeDefaultN = 2000000;
inline constexpr int kPurgeQuickN = 100000;
inline constexpr int kPurgeDefaultValueSize = 500;
inline constexpr int kCompactRuns = 3;      // delete + compact, each on a fresh copy
inline constexpr int kPurgeOneRuns = 20;    // single-key purges
inline constexpr int kPurgeBatchKeys = 100;  // keys per batched purge (fewer if -n < 1000)
inline constexpr int kPurgeBatchRuns = 3;

// Config is the validated, effective configuration passed to the runners.
struct Config {
  std::string subcommand;  // "engine" | "http" | "bloom" | "purge" | "all"
  int n = 0;               // effective -n (>= 1); already reflects -quick
  int c = 0;               // -c (>= 1)
  int value_size = 0;      // -value-size (>= 0)
  lsm::SyncMode sync = lsm::SyncMode::kInterval;
  std::string sync_name;
  bool quick = false;
  std::string json_path;   // "" = no JSON file
  std::string url;         // -url without trailing '/' ("" = in-process)
  std::string token;
  std::string dir;         // existing parent directory for data
  int tables = 0;          // -tables (>= 1)
  int64_t seed = 0;
  std::ostream* log = nullptr;  // progress / diagnostics (stderr)
};

void Logf(const Config& cfg, const std::string& msg);

// Phase is one timed phase. Latencies are microseconds.
struct Phase {
  int64_t ops = 0;
  double seconds = 0, ops_per_sec = 0;
  double p50_us = 0, p95_us = 0, p99_us = 0, max_us = 0;
  int64_t errors = 0;
};

struct BloomRun {
  Phase phase;
  double block_reads_per_lookup = 0;
  uint64_t bloom_checks = 0, bloom_negatives = 0, false_positives = 0;
};

struct BloomPair {
  BloomRun off, on;
  double speedup = 0;  // on.ops_per_sec / off.ops_per_sec (0 if off is 0)
};

struct EngineSection {
  Phase write, read;
};

struct HttpSection {
  std::string target;  // "in-process" or the -url value
  Phase write, read;
};

struct BloomSection {
  int64_t keys = 0, tables = 0, lookups = 0;
  BloomPair negative, positive;
};

// PurgeRun summarizes the calls of one way of removing keys. Times are per call.
struct PurgeRun {
  int64_t calls = 0, keys_per_call = 0;
  double median_ms = 0, p95_ms = 0, total_ms = 0;
  int64_t median_bytes_read = 0, median_bytes_written = 0, total_bytes_written = 0;
  int64_t median_tables_rewritten = 0;
  int64_t errors = 0;  // failed calls and failed checks
};

struct PurgeSection {
  int64_t keys = 0, value_size = 0;
  int64_t tables = 0, table_bytes = 0;  // the database every measurement starts from
  std::vector<int64_t> tables_per_tier;
  PurgeRun delete_compact, purge_one, purge_batch, purge_each;
};

struct Report {
  int version = kReportVersion;
  std::string timestamp;  // RFC 3339, UTC
  std::string compiler;   // e.g. "clang 16.0.0"
  std::string os, arch;
  int num_cpu = 0;
  Config config;
  std::optional<EngineSection> engine;
  std::optional<HttpSection> http;
  std::optional<BloomSection> bloom;
  std::optional<PurgeSection> purge;
};

// KeyName returns the benchmark key for index i: "key%016d".
std::string KeyName(int64_t i);
std::vector<std::string> MakeKeys(const std::string& prefix, int n);

// ValuePool is a fixed set of seeded random values; safe for concurrent reads.
class ValuePool {
 public:
  ValuePool(int64_t seed, int size);
  const std::string& Get(int64_t i) const { return vals_[static_cast<size_t>(i) % vals_.size()]; }

 private:
  std::vector<std::string> vals_;
};

// NewRng returns a deterministic generator for (seed, salt, worker). Each phase
// uses its own salt so phases do not share sequences.
std::mt19937_64 NewRng(int64_t seed, int64_t salt, int worker);
// Perm returns a seeded random permutation of [0, n).
std::vector<int> Perm(int64_t seed, int n);
// Intn returns a uniform integer in [0, n).
int Intn(std::mt19937_64& rng, int n);

// NewDataDir creates a fresh directory "<cfg.dir>/<name>-XXXXXX" for one database.
bool NewDataDir(const Config& cfg, const std::string& name, std::string* dir);
void RemoveAll(const std::string& dir);

// KvTarget returns the request target for a key: the path form with every byte
// outside [A-Za-z0-9-._~] percent-encoded ('/' becomes %2F), or the query form for
// the keys "." and "..".
std::string KvTarget(const std::string& key);

// Percentile returns the nearest-rank percentile of an ascending-sorted slice.
std::chrono::nanoseconds Percentile(const std::vector<std::chrono::nanoseconds>& sorted, double p);
// Summarize builds a Phase; lats is sorted in place.
Phase Summarize(int64_t ops, std::chrono::nanoseconds wall, std::vector<std::chrono::nanoseconds>& lats,
                int64_t errors);

// RunPhase executes op(worker, i) for every i in [0, total) on c threads. Worker w
// handles [w*total/c, (w+1)*total/c) in ascending order; each call is timed. Returns
// the phase and the first error (lowest worker, earliest index).
using OpFunc = std::function<lsm::Status(int worker, int64_t i)>;
Phase RunPhase(int64_t total, int c, const OpFunc& op, lsm::Status* first_err);

// Runners. A returned error is fatal for that section; per-operation failures are
// counted in Phase::errors. A runner may fill a partial section and still fail.
lsm::Status RunEngine(const Config& cfg, EngineSection* out);
lsm::Status RunHttp(const Config& cfg, HttpSection* out);
lsm::Status RunBloom(const Config& cfg, BloomSection* out);
lsm::Status RunPurge(const Config& cfg, PurgeSection* out);

// RenderMarkdown writes the human-readable report.
void RenderMarkdown(std::ostream& w, const Report& rep);
// ReportJson returns the JSON report (2-space indented, trailing newline).
std::string ReportJson(const Report& rep);
// SectionErrors sums per-operation errors over every section that ran.
int64_t SectionErrors(const Report& rep);

enum class ParseResult { kOk, kHelp, kUsage };
// ParseConfig parses the subcommand and flags (Dir and Log are left for Main).
ParseResult ParseConfig(const std::vector<std::string>& args, std::ostream& err, Config* cfg, std::string* msg);

// Main is the testable entry point: 0 success, 1 benchmark or setup errors, 2 usage.
int Main(const std::vector<std::string>& args, std::ostream& out, std::ostream& err);

}  // namespace cadibench
