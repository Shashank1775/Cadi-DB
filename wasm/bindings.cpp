// The engine in lsm/ plus the crash simulator in sim/, exposed to JavaScript with embind.
// site/src/engine/types.ts is the contract; site/src/engine/index.ts wraps this class.
//
// The database lives in /db and the crash scratch space in /crash, both in Emscripten's
// in-memory file system. Every call is synchronous and the engine starts no threads
// (Options::inline_background).

#include <emscripten/bind.h>
#include <emscripten/val.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "lsm/db.h"
#include "lsm/file.h"
#include "lsm/manifest.h"
#include "sim/sim_disk.h"

namespace {

using emscripten::val;

constexpr const char* kDbDir = "/db";
constexpr const char* kCrashDir = "/crash";
constexpr int kScanPage = 10000;
constexpr int kFillBatch = 100;
constexpr size_t kFooterSize = 48;

void Check(const lsm::Status& s) {
  if (!s.ok()) throw std::runtime_error(s.ToString());
}

// Throws a JavaScript Error carrying the message of a C++ exception. A bare C++ exception
// would reach the page as an opaque number.
template <typename F>
auto Guard(F&& f) -> decltype(f()) {
  std::string message;
  try {
    return f();
  } catch (const std::exception& e) {
    message = e.what();
  }
  val::global("Error").new_(message).throw_();
  __builtin_unreachable();
}

val NewObject() { return val::object(); }

val ToUint8Array(const std::string& bytes) {
  val view(emscripten::typed_memory_view(bytes.size(), bytes.data()));
  return val::global("Uint8Array").call<val>("from", view);  // copies out of wasm memory
}

uint64_t ReadLE64(const std::string& s, size_t pos) {
  uint64_t v = 0;
  for (int i = 7; i >= 0; i--) v = (v << 8) | static_cast<unsigned char>(s[pos + i]);
  return v;
}

size_t CountOccurrences(const std::string& haystack, const std::string& needle) {
  if (needle.empty()) return 0;
  size_t n = 0;
  for (size_t pos = haystack.find(needle); pos != std::string::npos;
       pos = haystack.find(needle, pos + 1)) {
    n++;
  }
  return n;
}

bool EndsWith(const std::string& s, const char* suffix) {
  std::string_view v(suffix);
  return s.size() >= v.size() && s.compare(s.size() - v.size(), v.size(), v) == 0;
}

// Deterministic generator for fill(): splitmix64.
uint64_t NextRandom(uint64_t* state) {
  uint64_t z = (*state += 0x9E3779B97F4A7C15ull);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
  return z ^ (z >> 31);
}

std::string TableName(uint64_t num) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%06llu%s", static_cast<unsigned long long>(num), lsm::kSstExt);
  return buf;
}

int64_t Micros(std::chrono::steady_clock::time_point since) {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now() - since)
      .count();
}

val PurgeReceiptToVal(const lsm::PurgeReceipt& r) {
  val out = NewObject();
  out.set("keys", static_cast<double>(r.keys));
  out.set("versionsRemoved", static_cast<double>(r.versions_removed));
  out.set("tablesChecked", static_cast<double>(r.tables_checked));
  out.set("tablesRuledOut", static_cast<double>(r.tables_ruled_out));
  val rewritten = val::array();
  for (const lsm::PurgedTable& t : r.rewritten) {
    val item = NewObject();
    item.set("oldName", TableName(t.old_num));
    item.set("newName", t.new_num == 0 ? val::null() : val(TableName(t.new_num)));
    item.set("tier", t.tier);
    item.set("oldBytes", static_cast<double>(t.old_bytes));
    item.set("newBytes", static_cast<double>(t.new_bytes));
    rewritten.call<void>("push", item);
  }
  out.set("rewritten", rewritten);
  val removed = val::array();
  for (const std::string& name : r.files_removed) removed.call<void>("push", name);
  out.set("filesRemoved", removed);
  out.set("bytesRead", static_cast<double>(r.bytes_read));
  out.set("bytesWritten", static_cast<double>(r.bytes_written));
  out.set("liveBytes", static_cast<double>(r.live_bytes));
  out.set("elapsedMicros", static_cast<double>(r.elapsed.count()));
  return out;
}

// Keeps the files of a directory in the order the page shows them: logs, tables, MANIFEST.
int KindRank(const std::string& name) {
  if (EndsWith(name, lsm::kWalExt)) return 0;
  if (EndsWith(name, lsm::kSstExt)) return 1;
  return 2;
}

class Engine {
 public:
  Engine() { Reset(val::undefined()); }
  ~Engine() { Shutdown(); }

  // options: {sync, memtableBytes, maxTableBytes}; missing fields keep sensible defaults.
  void Reset(const val& options) {
    Guard([&] {
      Shutdown();
      lsm::Options o;
      o.inline_background = true;
      o.memtable_size = 64 << 10;
      o.max_table_bytes = 128 << 10;
      if (options.typeOf().as<std::string>() == "object") {
        if (options["sync"].typeOf().as<std::string>() == "string") {
          o.sync_mode = options["sync"].as<std::string>() == "never" ? lsm::SyncMode::kNever
                                                                    : lsm::SyncMode::kAlways;
        }
        if (options["memtableBytes"].typeOf().as<std::string>() == "number") {
          o.memtable_size = options["memtableBytes"].as<int64_t>();
        }
        if (options["maxTableBytes"].typeOf().as<std::string>() == "number") {
          o.max_table_bytes = options["maxTableBytes"].as<int64_t>();
        }
      }
      opts_ = o;
      WipeDir(kDbDir);
      disk_ = std::make_unique<sim::SimDisk>(kDbDir);
      lsm::SetFileObserver(disk_.get());
      Check(lsm::DB::Open(kDbDir, opts_, &db_));
      live_keys_ = 0;
      live_keys_valid_ = true;
    });
  }

  void Put(const std::string& key, const std::string& value) {
    Guard([&] {
      Check(db_->Put(key, value));
      live_keys_valid_ = false;
    });
  }

  val Get(const std::string& key) {
    return Guard([&] {
      std::string value;
      lsm::Status s = db_->Get(key, &value);
      if (s.Is(lsm::Code::kNotFound)) return val::null();
      Check(s);
      return val(value);
    });
  }

  void Delete(const std::string& key) {
    Guard([&] {
      Check(db_->Delete(key));
      live_keys_valid_ = false;
    });
  }

  val Purge(const val& keys) {
    return Guard([&] {
      std::vector<std::string> list = emscripten::vecFromJSArray<std::string>(keys);
      lsm::PurgeReceipt receipt;
      live_keys_valid_ = false;
      Check(db_->Purge(list, &receipt));
      return PurgeReceiptToVal(receipt);
    });
  }

  // Writes "item/000000" .. "item/<count-1>" with values of 90 to 110 printable bytes.
  void Fill(int count, double seed) {
    Guard([&] {
      uint64_t state = static_cast<uint64_t>(seed);
      static const char kAlphabet[] =
          "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
      for (int base = 0; base < count; base += kFillBatch) {
        lsm::Batch batch;
        for (int i = base; i < std::min(count, base + kFillBatch); i++) {
          char key[32];
          std::snprintf(key, sizeof key, "item/%06d", i);
          std::string value(90 + NextRandom(&state) % 21, ' ');
          for (char& c : value) c = kAlphabet[NextRandom(&state) % (sizeof kAlphabet - 1)];
          batch.Put(key, value);
        }
        Check(db_->Write(batch));
      }
      live_keys_valid_ = false;
    });
  }

  void Flush() { Guard([&] { Check(db_->Flush()); }); }

  void Compact() { Guard([&] { Check(db_->Compact()); }); }

  val Files() {
    return Guard([&] { return FilesOf(kDbDir, /*main_db=*/true, /*needles=*/{}); });
  }

  val ReadFile(const std::string& name) {
    return Guard([&] {
      std::string bytes;
      Check(lsm::ReadFileToString(lsm::JoinPath(kDbDir, name), &bytes));
      return ToUint8Array(bytes);
    });
  }

  val Stats() {
    return Guard([&] {
      lsm::Stats st = db_->GetStats();
      val out = NewObject();
      out.set("tables", static_cast<double>(st.tables));
      val tiers = val::array();
      for (int64_t n : st.tables_per_tier) tiers.call<void>("push", static_cast<double>(n));
      out.set("tablesPerTier", tiers);
      out.set("tableBytes", static_cast<double>(st.table_bytes));
      out.set("memtableEntries", static_cast<double>(st.memtable_entries));
      out.set("memtableBytes", static_cast<double>(st.memtable_bytes));
      out.set("flushes", static_cast<double>(st.flushes));
      out.set("compactions", static_cast<double>(st.compactions));
      out.set("compactionBytesWritten", static_cast<double>(st.compaction_bytes_written));
      out.set("walSyncs", static_cast<double>(st.wal_syncs));
      out.set("liveKeys", static_cast<double>(LiveKeys(db_.get())));
      return out;
    });
  }

  void BeginTrace() { disk_->BeginTrace(); }

  val Trace() {
    val out = val::array();
    for (const sim::DiskEvent& e : disk_->Events()) {
      val item = NewObject();
      item.set("op", std::string(sim::OpName(e.op)));
      item.set("name", e.name);
      item.set("to", e.to);
      item.set("bytes", static_cast<double>(e.bytes));
      out.call<void>("push", item);
    }
    return out;
  }

  val CrashTest(int after_events, const std::string& survival, const val& keys,
                const val& needles) {
    return Guard([&] {
      std::vector<std::string> key_list = emscripten::vecFromJSArray<std::string>(keys);
      std::vector<std::string> needle_list = emscripten::vecFromJSArray<std::string>(needles);
      sim::Survival s = sim::Survival::kSyncedOnly;
      if (survival == "names-only") s = sim::Survival::kNamesOnly;
      else if (survival == "torn") s = sim::Survival::kTorn;
      else if (survival == "everything") s = sim::Survival::kEverything;
      else if (survival != "synced-only") throw std::runtime_error("unknown survival " + survival);

      sim::DiskImage image = disk_->ImageAfter(static_cast<size_t>(after_events), s);
      Check(sim::WriteImage(image, kCrashDir));

      val out = NewObject();
      out.set("filesAfterCrash", FilesOf(kCrashDir, /*main_db=*/false, needle_list));

      // The main observer stays installed. It only records files directly in /db, so
      // nothing that happens in /crash reaches the trace.
      auto start = std::chrono::steady_clock::now();
      std::unique_ptr<lsm::DB> db;
      lsm::Status open = lsm::DB::Open(kCrashDir, opts_, &db);
      int64_t micros = Micros(start);
      val values = NewObject();
      double live = 0;
      if (open.ok()) {
        for (const std::string& k : key_list) {
          std::string v;
          lsm::Status g = db->Get(k, &v);
          if (g.Is(lsm::Code::kNotFound)) values.set(k, val::null());
          else {
            Check(g);
            values.set(k, v);
          }
        }
        live = static_cast<double>(LiveKeys(db.get()));
        out.set("filesAfterRecovery", FilesOf(kCrashDir, /*main_db=*/false, needle_list));
        Check(db->Close());
      } else {
        out.set("filesAfterRecovery", FilesOf(kCrashDir, /*main_db=*/false, needle_list));
      }
      db.reset();
      WipeDir(kCrashDir);
      out.set("openError", open.ok() ? val::null() : val(open.ToString()));
      out.set("values", values);
      out.set("liveKeys", live);
      out.set("recoveryMicros", static_cast<double>(micros));
      return out;
    });
  }

 private:
  void Shutdown() {
    if (db_) {
      (void)db_->Close();
      db_.reset();
    }
    lsm::SetFileObserver(nullptr);
    disk_.reset();
  }

  static void WipeDir(const char* dir) {
    lsm::CreateDirAll(dir);
    std::vector<std::string> names;
    if (!lsm::ListDir(dir, &names).ok()) return;
    for (const std::string& n : names) (void)lsm::RemoveFile(lsm::JoinPath(dir, n));
  }

  // Counts live keys with keys-only scans. The count of the main database is cached until
  // the next write.
  int64_t LiveKeys(lsm::DB* db) {
    if (db == db_.get() && live_keys_valid_) return live_keys_;
    int64_t n = 0;
    lsm::ScanOptions so;
    so.limit = kScanPage;
    so.keys_only = true;
    for (;;) {
      lsm::ScanResult page;
      Check(db->Scan(so, &page));
      n += static_cast<int64_t>(page.items.size());
      if (!page.has_next) break;
      so.start = page.next;
    }
    if (db == db_.get()) {
      live_keys_ = n;
      live_keys_valid_ = true;
    }
    return n;
  }

  // Lists a directory as FileInfo (main database) or CrashFile (crash directory) objects.
  val FilesOf(const char* dir, bool main_db, const std::vector<std::string>& needles) {
    std::vector<std::string> names;
    Check(lsm::ListDir(dir, &names));
    std::erase_if(names, [&](const std::string& n) {
      return n == lsm::kLockFileName || (main_db && n == lsm::kManifestTmpFileName);
    });

    lsm::Manifest manifest;
    bool found = false;
    if (main_db) Check(lsm::ReadManifest(dir, &manifest, &found));
    auto table_info = [&](const std::string& name) -> const lsm::ManifestTable* {
      uint64_t num = 0;
      std::string ext;
      if (!lsm::ParseFileName(name, &num, &ext)) return nullptr;
      for (const lsm::ManifestTable& t : manifest.tables) {
        if (t.num == num) return &t;
      }
      return nullptr;
    };
    auto seq_of = [&](const std::string& name) -> uint64_t {
      const lsm::ManifestTable* t = table_info(name);
      return t ? t->seq : 0;
    };
    std::sort(names.begin(), names.end(), [&](const std::string& a, const std::string& b) {
      int ra = KindRank(a), rb = KindRank(b);
      if (ra != rb) return ra < rb;
      if (ra == 1 && main_db) {
        uint64_t sa = seq_of(a), sb = seq_of(b);
        if (sa != sb) return sa > sb;
      }
      return a < b;
    });

    val out = val::array();
    for (const std::string& name : names) {
      std::string bytes;
      Check(lsm::ReadFileToString(lsm::JoinPath(dir, name), &bytes));
      val item = NewObject();
      item.set("name", name);
      item.set("size", static_cast<double>(bytes.size()));
      if (!main_db) {
        double hits = 0;
        for (const std::string& needle : needles) hits += CountOccurrences(bytes, needle);
        item.set("needleHits", hits);
        out.call<void>("push", item);
        continue;
      }
      int rank = KindRank(name);
      item.set("kind", std::string(rank == 0 ? "log" : rank == 1 ? "table" : "manifest"));
      item.set("syncedSize", static_cast<double>(disk_->SyncedBytes(name)));
      const lsm::ManifestTable* t = rank == 1 ? table_info(name) : nullptr;
      item.set("tier", t ? val(t->tier) : val::null());
      item.set("seq", t ? val(static_cast<double>(t->seq)) : val::null());
      // The footer's fifth field is the entry count, tombstones included.
      bool has_footer = rank == 1 && bytes.size() >= kFooterSize;
      item.set("entries", has_footer ? val(static_cast<double>(ReadLE64(
                                           bytes, bytes.size() - kFooterSize + 32)))
                                     : val::null());
      out.call<void>("push", item);
    }
    return out;
  }

  lsm::Options opts_;
  std::unique_ptr<sim::SimDisk> disk_;
  std::unique_ptr<lsm::DB> db_;
  int64_t live_keys_ = 0;
  bool live_keys_valid_ = false;
};

}  // namespace

EMSCRIPTEN_BINDINGS(cadi) {
  emscripten::class_<Engine>("Engine")
      .constructor<>()
      .function("reset", &Engine::Reset)
      .function("put", &Engine::Put)
      .function("get", &Engine::Get)
      .function("delete", &Engine::Delete)
      .function("purge", &Engine::Purge)
      .function("fill", &Engine::Fill)
      .function("flush", &Engine::Flush)
      .function("compact", &Engine::Compact)
      .function("files", &Engine::Files)
      .function("readFile", &Engine::ReadFile)
      .function("stats", &Engine::Stats)
      .function("beginTrace", &Engine::BeginTrace)
      .function("trace", &Engine::Trace)
      .function("crashTest", &Engine::CrashTest);
}
