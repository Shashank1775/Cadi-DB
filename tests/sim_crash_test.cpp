#include <boost/test/unit_test.hpp>

#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "lsm/db.h"
#include "lsm/db_impl.h"
#include "lsm/file.h"
#include "sim/sim_disk.h"
#include "test_util.h"

namespace lsm {
struct DBTestPeer {
  static VersionPtr Current(DB& db) {
    std::lock_guard l(db.impl_->mu_);
    return db.impl_->current_;
  }
};
}  // namespace lsm

using namespace sim;
using lsm::DB;
using lsm::Options;
using lsm::Status;
using testutil::Fmt;

// The test from docs/PURGE.md ("How it is tested"): run a purge, cut the power after every
// single file operation in every way the SimDisk models, open what is left with the real
// engine and look at the raw bytes. Then do it again for crashes during that recovery.

namespace {

using Model = std::map<std::string, std::string>;

constexpr Survival kModes[] = {Survival::kSyncedOnly, Survival::kNamesOnly, Survival::kTorn,
                               Survival::kEverything};

const char* ModeName(Survival s) {
  switch (s) {
    case Survival::kSyncedOnly:
      return "synced-only";
    case Survival::kNamesOnly:
      return "names-only";
    case Survival::kTorn:
      return "torn";
    case Survival::kEverything:
      return "everything";
  }
  return "?";
}

// Fillers sort before and after the victim, so that in a split run it is in a middle table.
const std::string kVictim = "m-victim-key-7f3a9c41";
const std::string kFresh = "fresh-value-after-the-purge-" + std::string(20, 'W');

Options TinyOptions(lsm::SyncMode sync) {
  Options o;
  o.inline_background = true;
  o.sync_mode = sync;
  o.memtable_size = 300;
  o.block_size = 128;
  o.max_table_bytes = 100;
  o.tier_fanout = 4;
  return o;
}

Model ScanAll(DB& db) {
  Model out;
  lsm::ScanOptions so;
  so.limit = lsm::kMaxScanLimit;
  lsm::ScanResult r;
  BOOST_REQUIRE(db.Scan(so, &r).ok());
  BOOST_REQUIRE(!r.has_next);
  for (lsm::KV& kv : r.items) out[kv.key] = std::move(kv.value);
  return out;
}

std::string Hex(const std::string& s) {
  std::string out;
  for (char c : s) out += Fmt("%02x", static_cast<unsigned>(static_cast<uint8_t>(c)));
  return out;
}

// ImageHas searches every file, MANIFEST.tmp included, for the bytes and for their hex
// form, which is how a pending purge stores a key in the MANIFEST.
bool ImageHas(const std::string& dir, const std::string& needle) {
  const std::string hex = Hex(needle);
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    std::string data = testutil::ReadFile(e.path().string());
    if (data.find(needle) != std::string::npos || data.find(hex) != std::string::npos) return true;
  }
  return false;
}

// World is a database in which the victim key has several versions in several tables and
// one in the log, plus the states a recovery is allowed to produce.
struct World {
  testutil::TempDir tmp;  // first, so that it is removed last
  lsm::SyncMode sync;
  bool put_after = false;             // a Put of the victim follows the purge, inside the trace
  size_t ack_event = 0;               // number of events when that Put was acknowledged
  Model final_model;                  // the state when everything is done
  std::vector<Model> prefixes;        // prefixes[j]: the state after j operations
  std::vector<std::string> victim_values;
  std::vector<DiskEvent> trace;       // the events of the purge
  std::unique_ptr<SimDisk> disk;
  std::unique_ptr<DB> db;
  std::string dir = tmp.Sub("db");
  std::string where1 = tmp.Sub("image1");
  std::string where2 = tmp.Sub("image2");

  bool strict() const { return sync == lsm::SyncMode::kAlways; }
};

void Build(World* w, lsm::SyncMode sync, bool put_after) {
  w->sync = sync;
  w->put_after = put_after;
  BOOST_REQUIRE(lsm::CreateDirAll(w->dir).ok());
  w->disk = std::make_unique<SimDisk>(w->dir);
  lsm::SetFileObserver(w->disk.get());
  w->db = testutil::OpenDB(w->dir, TinyOptions(sync));
  DB& db = *w->db;
  Model cur;
  w->prefixes.push_back(cur);
  auto done = [&] { w->prefixes.push_back(cur); };
  for (int i = 0; i < 70; i++) {
    if (i % 4 == 0) {
      std::string v = Fmt("victim-value-%02d-", i) + std::string(20, 'A' + i % 26);
      BOOST_REQUIRE(db.Put(kVictim, v).ok());
      cur[kVictim] = v;
      w->victim_values.push_back(v);
    } else if (i % 9 == 5) {
      lsm::Batch b;  // two keys that must always change together
      std::string v = Fmt("pair-%02d", i);
      b.Put("pair-a", v);
      b.Put("pair-b", v);
      BOOST_REQUIRE(db.Write(b).ok());
      cur["pair-a"] = cur["pair-b"] = v;
    } else if (i % 7 == 3) {
      std::string k = Fmt("a-filler-%d", i % 9);
      BOOST_REQUIRE(db.Delete(k).ok());
      cur.erase(k);
    } else {
      std::string k = (i % 2 ? Fmt("a-filler-%d", i % 9) : Fmt("z-filler-%d", i % 9)),
                  v = Fmt("fv-%02d-", i) + std::string(18, 'z');
      BOOST_REQUIRE(db.Put(k, v).ok());
      cur[k] = v;
    }
    done();
  }
  std::string last = "victim-value-last-" + std::string(20, 'Q');
  BOOST_REQUIRE(db.Put(kVictim, last).ok());
  cur[kVictim] = last;
  w->victim_values.push_back(last);
  done();
  lsm::Stats st = db.GetStats();
  BOOST_REQUIRE_MESSAGE(st.tables >= 3, "the victim should be spread over several tables, tables=" << st.tables);
  {
    // The victim must sit in the middle table of a run that was split into several.
    lsm::VersionPtr v = lsm::DBTestPeer::Current(db);
    bool middle = false;
    for (size_t i = 1; i + 1 < v->tables.size(); i++) {
      const lsm::Table& t = *v->tables[i];
      if (v->tables[i - 1]->seq == t.seq && v->tables[i + 1]->seq == t.seq &&
          t.smallest <= kVictim && kVictim <= t.largest) {
        middle = true;
      }
    }
    BOOST_REQUIRE_MESSAGE(middle, "the victim is not in a middle table of a split run");
  }
  BOOST_REQUIRE(st.memtable_entries >= 1);

  w->disk->BeginTrace();
  BOOST_REQUIRE(db.Purge({kVictim}, nullptr).ok());
  w->final_model = cur;
  if (put_after) {
    BOOST_REQUIRE(db.Put(kVictim, kFresh).ok());
    w->ack_event = w->disk->Events().size();
    w->final_model[kVictim] = kFresh;
  }
  w->trace = w->disk->Events();
  lsm::SetFileObserver(nullptr);
  BOOST_REQUIRE(w->trace.size() > 20u);
}

enum class Outcome { kFound, kPurged, kFresh };  // kFresh: purged, then written again

// Recovery opens image in where (optionally watching the recovery with *trace) and checks
// everything the promise says. It returns what it found.
class Recovery {
 public:
  explicit Recovery(const World& w) : w_(w) {}

  Outcome Run(const DiskImage& image, const std::string& where,
              std::unique_ptr<SimDisk>* trace = nullptr) {
    if (trace == nullptr) {
      auto it = cache_.find(image);
      if (it != cache_.end()) return it->second;
    }
    BOOST_REQUIRE(WriteImage(image, where).ok());
    if (trace != nullptr) {
      *trace = std::make_unique<SimDisk>(where);
      lsm::SetFileObserver(trace->get());
    }
    std::unique_ptr<DB> db;
    Status s = DB::Open(where, TinyOptions(w_.sync), &db);
    lsm::SetFileObserver(nullptr);
    BOOST_REQUIRE_MESSAGE(s.ok(), "Open: " << s.ToString());
    opens_++;

    Model got = ScanAll(*db);
    std::string v;
    Status g = db->Get(kVictim, &v);
    BOOST_REQUIRE(g.ok() == (got.count(kVictim) == 1));
    if (g.ok()) BOOST_REQUIRE(v == got[kVictim]);
    const bool has = g.ok();
    const bool fresh = has && v == kFresh;

    // The state must be exactly the state after some whole operation. With an fsync per
    // write that is the last one; otherwise the unsynced tail may be missing, but never
    // half of a batch. After the purge the victim is gone, or (if it was written again)
    // has the new value.
    bool matched = false;
    if (fresh) {
      matched = w_.put_after && got == w_.final_model;
    } else {
      size_t first = w_.strict() ? w_.prefixes.size() - 1 : 0;
      for (size_t j = first; j < w_.prefixes.size() && !matched; j++) {
        Model want = w_.prefixes[j];
        if (!has) {
          if (!want.count(kVictim)) continue;
          want.erase(kVictim);
        }
        matched = got == want;
      }
      if (!has && w_.put_after && !w_.strict()) {
        Model want = w_.final_model;  // the new write was lost with the unsynced tail
        want.erase(kVictim);
        matched = matched || got == want;
      }
    }
    BOOST_REQUIRE_MESSAGE(matched, "recovered state is not the state after any operation");

    if (!has) {
      BOOST_REQUIRE_MESSAGE(!ImageHas(where, kVictim), "the key is still in a file");
    }
    if (!has || fresh) {
      for (const std::string& val : w_.victim_values) {
        BOOST_REQUIRE_MESSAGE(!ImageHas(where, val), "a value of the key is still in a file");
      }
    }
    BOOST_REQUIRE(db->Close().ok());
    Outcome out = fresh ? Outcome::kFresh : has ? Outcome::kFound : Outcome::kPurged;
    if (trace == nullptr) cache_[image] = out;
    return out;
  }

  size_t opens() const { return opens_; }
  size_t distinct() const { return cache_.size(); }

 private:
  const World& w_;
  std::map<DiskImage, Outcome> cache_;
  size_t opens_ = 0;
};

// Crashes the purge after every event, in every way, then crashes the recovery of some of
// those crashes after every event. Returns the number of crash states checked.
size_t RunAll(lsm::SyncMode sync, bool put_after, const char* label) {
  World w;
  Build(&w, sync, put_after);
  Recovery rec(w);
  const size_t total = w.trace.size();
  size_t checked = 0;

  // First crash.
  std::vector<std::pair<size_t, Survival>> samples;
  for (Survival s : kModes) {
    bool purged = false;
    size_t flipped = 0;
    for (size_t n = 0; n <= total; n++) {
      DiskImage image = w.disk->ImageAfter(n, s);
      Outcome o = rec.Run(image, w.where1);
      checked++;
      if (n == 0) {
        BOOST_REQUIRE_MESSAGE(o == Outcome::kFound, label << " " << ModeName(s)
                                                          << ": purged before it started");
      }
      if (purged) {
        BOOST_REQUIRE_MESSAGE(o != Outcome::kFound,
                              label << " " << ModeName(s) << ": the key came back at event " << n
                                    << " of " << total);
      }
      if (w.put_after && w.strict() && n >= w.ack_event) {
        BOOST_REQUIRE_MESSAGE(o == Outcome::kFresh,
                              label << " " << ModeName(s) << ": the acknowledged Put was lost at "
                                    << "event " << n << " of " << total);
      }
      if (o != Outcome::kFound && !purged) {
        purged = true;
        flipped = n;
        samples.push_back({n == 0 ? 0 : n - 1, s});  // the last crash that is not purged yet
        samples.push_back({n, s});
      }
    }
    BOOST_REQUIRE_MESSAGE(purged, label << " " << ModeName(s) << ": never purged");
    BOOST_TEST_MESSAGE(label << " " << ModeName(s) << ": purge becomes durable at event "
                             << flipped << " of " << total);
    // Spread more samples over the whole purge: mid-flush, mid-rewrite, mid-cleanup.
    for (int i = 1; i <= 2; i++) samples.push_back({total * i / 3, s});
  }

  // Second crash: during the recovery of a sampled first crash.
  size_t second_states = 0;
  std::set<DiskImage> done;
  for (const auto& [n, s] : samples) {
    DiskImage first = w.disk->ImageAfter(n, s);
    if (!done.insert(first).second) continue;
    std::unique_ptr<SimDisk> trace;
    Outcome o1 = rec.Run(first, w.where1, &trace);
    const size_t events = trace->Events().size();
    for (Survival s2 : kModes) {
      for (size_t m = 0; m <= events; m++) {
        Outcome o2 = rec.Run(trace->ImageAfter(m, s2), w.where2);
        checked++;
        second_states++;
        if (o1 != Outcome::kFound) {
          BOOST_REQUIRE_MESSAGE(o2 != Outcome::kFound,
                                label << ": a crash during recovery (event " << m << " of " << events
                                      << ", " << ModeName(s2) << ") brought the key back");
        }
      }
    }
  }
  BOOST_TEST_MESSAGE(label << ": " << second_states << " second crashes from " << done.size()
                           << " first crashes");
  std::fprintf(stderr,
               "sim_crash [%s]: %zu events in the purge, %zu crash states checked, %zu distinct "
               "images opened\n",
               label, total, checked, rec.distinct());
  return checked;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(sim_crash)

// A Put of the purged key follows the purge: once acknowledged it survives every crash.
BOOST_AUTO_TEST_CASE(purge_survives_a_crash_after_every_operation_sync_always) {
  RunAll(lsm::SyncMode::kAlways, true, "always");
}

BOOST_AUTO_TEST_CASE(purge_survives_a_crash_after_every_operation_sync_never) {
  RunAll(lsm::SyncMode::kNever, true, "never");
}

BOOST_AUTO_TEST_SUITE_END()
