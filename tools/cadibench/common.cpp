// Shared helpers: keys, values, RNGs and timed phases.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <thread>

#include <unistd.h>

#include "tools/cadibench/bench.h"

namespace cadibench {

using Clock = std::chrono::steady_clock;
using std::chrono::nanoseconds;

void Logf(const Config& cfg, const std::string& msg) {
  if (cfg.log) *cfg.log << "cadibench: " << msg << "\n" << std::flush;
}

std::string KeyName(int64_t i) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "key%016lld", static_cast<long long>(i));
  return buf;
}

std::vector<std::string> MakeKeys(const std::string& prefix, int n) {
  std::vector<std::string> keys(n);
  for (int j = 0; j < n; j++) keys[j] = prefix + KeyName(j);
  return keys;
}

ValuePool::ValuePool(int64_t seed, int size) {
  std::mt19937_64 rng(static_cast<uint64_t>(seed ^ 0x5eed));
  vals_.resize(kValuePoolSize);
  for (auto& v : vals_) {
    v.resize(size);
    for (int i = 0; i < size; i++) v[i] = static_cast<char>(rng() & 0xff);
  }
}

std::mt19937_64 NewRng(int64_t seed, int64_t salt, int worker) {
  return std::mt19937_64(static_cast<uint64_t>(seed * 1000003 + salt * 7919 + worker));
}

int Intn(std::mt19937_64& rng, int n) {
  // Plain modulo keeps the sequence identical across standard libraries.
  return static_cast<int>(rng() % static_cast<uint64_t>(n));
}

std::vector<int> Perm(int64_t seed, int n) {
  std::vector<int> p(n);
  for (int i = 0; i < n; i++) p[i] = i;
  std::mt19937_64 rng(static_cast<uint64_t>(seed));
  // Fisher-Yates with the same generator on every platform.
  for (int i = n - 1; i > 0; i--) {
    int j = static_cast<int>(rng() % static_cast<uint64_t>(i + 1));
    std::swap(p[i], p[j]);
  }
  return p;
}

std::string KvTarget(const std::string& key) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  auto escape = [](const std::string& s, bool query) {
    std::string out;
    for (unsigned char c : s) {
      if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
        out.push_back(static_cast<char>(c));
      } else if (query && c == ' ') {
        out.push_back('+');
      } else {
        out.push_back('%');
        out.push_back(kHex[c >> 4]);
        out.push_back(kHex[c & 15]);
      }
    }
    return out;
  };
  if (key == "." || key == "..") return "/v1/kv?key=" + escape(key, true);
  return "/v1/kv/" + escape(key, false);
}

nanoseconds Percentile(const std::vector<nanoseconds>& sorted, double p) {
  if (sorted.empty()) return nanoseconds(0);
  int64_t idx = static_cast<int64_t>(std::ceil(p / 100 * static_cast<double>(sorted.size()))) - 1;
  idx = std::clamp<int64_t>(idx, 0, static_cast<int64_t>(sorted.size()) - 1);
  return sorted[idx];
}

namespace {
double Micros(nanoseconds d) { return static_cast<double>(d.count()) / 1000.0; }
}  // namespace

Phase Summarize(int64_t ops, nanoseconds wall, std::vector<nanoseconds>& lats, int64_t errors) {
  std::sort(lats.begin(), lats.end());
  Phase ph;
  ph.ops = ops;
  ph.seconds = static_cast<double>(wall.count()) / 1e9;
  ph.errors = errors;
  if (ph.seconds > 0) ph.ops_per_sec = static_cast<double>(ops) / ph.seconds;
  ph.p50_us = Micros(Percentile(lats, 50));
  ph.p95_us = Micros(Percentile(lats, 95));
  ph.p99_us = Micros(Percentile(lats, 99));
  if (!lats.empty()) ph.max_us = Micros(lats.back());
  return ph;
}

Phase RunPhase(int64_t total, int c, const OpFunc& op, lsm::Status* first_err) {
  if (c < 1) c = 1;
  std::vector<std::vector<nanoseconds>> lats(c);
  std::vector<int64_t> err_counts(c, 0);
  std::vector<lsm::Status> first(c);
  std::vector<std::thread> threads;
  threads.reserve(c);
  auto start = Clock::now();
  for (int w = 0; w < c; w++) {
    int64_t lo = w * total / c, hi = (w + 1) * total / c;
    threads.emplace_back([&, w, lo, hi] {
      auto& l = lats[w];
      l.reserve(static_cast<size_t>(hi - lo));
      for (int64_t i = lo; i < hi; i++) {
        auto t0 = Clock::now();
        lsm::Status s = op(w, i);
        l.push_back(std::chrono::duration_cast<nanoseconds>(Clock::now() - t0));
        if (!s.ok()) {
          err_counts[w]++;
          if (first[w].ok()) first[w] = s;
        }
      }
    });
  }
  for (auto& t : threads) t.join();
  auto wall = std::chrono::duration_cast<nanoseconds>(Clock::now() - start);

  std::vector<nanoseconds> all;
  all.reserve(static_cast<size_t>(total));
  int64_t errs = 0;
  *first_err = lsm::Status::OK();
  for (int w = 0; w < c; w++) {
    all.insert(all.end(), lats[w].begin(), lats[w].end());
    errs += err_counts[w];
    if (first_err->ok() && !first[w].ok()) *first_err = first[w];
  }
  return Summarize(total, wall, all, errs);
}

bool NewDataDir(const Config& cfg, const std::string& name, std::string* dir) {
  std::string tmpl = cfg.dir + "/" + name + "-XXXXXX";
  std::vector<char> buf(tmpl.begin(), tmpl.end());
  buf.push_back('\0');
  if (mkdtemp(buf.data()) == nullptr) return false;
  *dir = buf.data();
  return true;
}

void RemoveAll(const std::string& dir) {
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

int64_t SectionErrors(const Report& rep) {
  int64_t n = 0;
  if (rep.engine) n += rep.engine->write.errors + rep.engine->read.errors;
  if (rep.http) n += rep.http->write.errors + rep.http->read.errors;
  if (rep.bloom) {
    for (const BloomPair* p : {&rep.bloom->negative, &rep.bloom->positive}) {
      n += p->off.phase.errors + p->on.phase.errors;
    }
  }
  if (const auto& p = rep.purge) {
    n += p->delete_compact.errors + p->purge_one.errors + p->purge_batch.errors +
         p->purge_each.errors;
  }
  return n;
}

}  // namespace cadibench
