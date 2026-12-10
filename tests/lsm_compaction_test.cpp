#include <boost/test/unit_test.hpp>

#include <atomic>
#include <future>
#include <map>
#include <thread>

#include "lsm/db.h"
#include "lsm/db_impl.h"
#include "test_util.h"

using namespace lsm;
using testutil::Fmt;
using testutil::OpenDB;

namespace {

TablePtr T(uint64_t num, uint64_t seq, int tier) { return Table::Synthetic(num, seq, tier); }

std::vector<uint64_t> Nums(const std::vector<TablePtr>& ts) {
  std::vector<uint64_t> out;
  for (const auto& t : ts) out.push_back(t->num);
  return out;
}

void Must(const Status& s, const char* what) { BOOST_REQUIRE_MESSAGE(s.ok(), what << ": " << s.ToString()); }

void CheckGet(DB& db, const std::string& key, const std::string& want) {
  std::string v;
  Status s = db.Get(key, &v);
  BOOST_REQUIRE_MESSAGE(s.ok(), "Get(" << key << "): " << s.ToString());
  BOOST_REQUIRE_MESSAGE(v == want, "Get(" << key << ") = " << v << ", want " << want);
}

Stats WaitStats(DB& db, const char* what, const std::function<bool(const Stats&)>& cond) {
  Stats s;
  bool ok = testutil::WaitFor([&] {
    s = db.GetStats();
    return cond(s);
  });
  BOOST_REQUIRE_MESSAGE(ok, "timed out waiting for " << what << ": tables=" << s.tables
                                                     << " compactions=" << s.compactions);
  return s;
}

using Nv = std::vector<uint64_t>;
using Tiers = std::vector<int64_t>;

}  // namespace

BOOST_AUTO_TEST_SUITE(compaction)

BOOST_AUTO_TEST_CASE(pick_lowest_tier) {
  VersionPtr v = MakeVersion({T(1, 20, 0), T(2, 15, 1), T(3, 12, 1), T(4, 2, 2), T(5, 1, 2)});
  std::vector<TablePtr> in;
  int out_tier;
  bool drop;
  BOOST_REQUIRE(CompactPick(*v, 2, &in, &out_tier, &drop));
  BOOST_TEST((Nums(in) == Nv{2, 3}));
  BOOST_TEST(out_tier == 2);
  BOOST_TEST(!drop);
}

BOOST_AUTO_TEST_CASE(pick_input_order_and_drop) {
  VersionPtr v = MakeVersion({T(9, 28, 0), T(7, 30, 0), T(8, 29, 0)});
  std::vector<TablePtr> in;
  int out_tier;
  bool drop;
  BOOST_REQUIRE(CompactPick(*v, 3, &in, &out_tier, &drop));
  BOOST_TEST((Nums(in) == Nv{7, 8, 9}));
  BOOST_TEST(out_tier == 1);
  BOOST_TEST(drop);
}

BOOST_AUTO_TEST_CASE(pick_drop_only_with_no_older_table) {
  VersionPtr v = MakeVersion({T(10, 50, 0), T(11, 49, 0), T(3, 5, 1)});
  std::vector<TablePtr> in;
  int out_tier;
  bool drop;
  BOOST_REQUIRE(CompactPick(*v, 2, &in, &out_tier, &drop));
  BOOST_TEST(in.size() == 2u);
  BOOST_TEST(out_tier == 1);
  BOOST_TEST(!drop);
}

BOOST_AUTO_TEST_CASE(pick_none) {
  VersionPtr v = MakeVersion({T(1, 1, 0), T(2, 2, 0), T(3, 3, 1)});
  std::vector<TablePtr> in;
  int out_tier = 7;
  bool drop = true;
  BOOST_TEST(!CompactPick(*v, 3, &in, &out_tier, &drop));
  BOOST_TEST(in.empty());
  BOOST_TEST(out_tier == 0);
  BOOST_TEST(!drop);
  VersionPtr empty = MakeVersion({});
  BOOST_TEST(!CompactPick(*empty, 2, &in, &out_tier, &drop));
}

BOOST_AUTO_TEST_CASE(auto_tier) {
  testutil::TempDir dir;
  Options opts;
  opts.tier_fanout = 2;
  opts.sync_mode = SyncMode::kNever;
  std::map<std::string, std::string> want;
  {
    auto db = OpenDB(dir.path(), opts);
    for (int r = 0; r < 4; r++) {
      for (int i = 0; i < 200; i++) {
        std::string k = Fmt("r%d-k%04d", r, i), v = Fmt("val-%d-%d", r, i);
        Must(db->Put(k, v), "Put");
        want[k] = v;
      }
      Must(db->Flush(), "Flush");
    }
    Stats s = WaitStats(*db, "one table in tier 2", [](const Stats& s) {
      return s.tables == 1 && s.tables_per_tier.size() == 3 && s.tables_per_tier[2] == 1;
    });
    BOOST_TEST(s.compactions >= 3u);
    for (const auto& [k, v] : want) CheckGet(*db, k, v);
    Must(db->Close(), "Close");
  }
  auto db = OpenDB(dir.path(), opts);
  BOOST_TEST(db->GetStats().tables == 1);
  for (const auto& [k, v] : want) CheckGet(*db, k, v);
}

BOOST_AUTO_TEST_CASE(shadowing) {
  testutil::TempDir dir;
  Options opts;
  opts.tier_fanout = 2;
  opts.sync_mode = SyncMode::kNever;
  {
    auto db = OpenDB(dir.path(), opts);
    Must(db->Put("k", "v1"), "Put");
    Must(db->Put("f", "filler"), "Put");
    Must(db->Flush(), "Flush");
    Must(db->Put("x", "1"), "Put");
    Must(db->Flush(), "Flush");
    WaitStats(*db, "tier-1 table holding k=v1", [](const Stats& s) {
      return s.tables_per_tier.size() == 2 && s.tables_per_tier[0] == 0 && s.tables_per_tier[1] == 1;
    });
    CheckGet(*db, "k", "v1");
    Must(db->Put("k", "v2"), "Put");
    Must(db->Flush(), "Flush");
    CheckGet(*db, "k", "v2");
    ScanOptions o;
    o.prefix = "k";
    ScanResult r;
    Must(db->Scan(o, &r), "Scan");
    BOOST_REQUIRE(r.items.size() == 1u);
    BOOST_TEST(r.items[0].key == "k");
    BOOST_TEST(r.items[0].value == "v2");
    for (int i = 0; i < 3; i++) {
      Must(db->Put(Fmt("y%d", i), "1"), "Put");
      Must(db->Flush(), "Flush");
    }
    WaitStats(*db, "compactions to settle", [](const Stats& s) {
      return s.compactions >= 2 && !s.tables_per_tier.empty() && s.tables_per_tier[0] < 2;
    });
    CheckGet(*db, "k", "v2");
    Must(db->Close(), "Close");
  }
  auto db = OpenDB(dir.path(), opts);
  CheckGet(*db, "k", "v2");
  ScanOptions o;
  o.prefix = "k";
  ScanResult r;
  Must(db->Scan(o, &r), "Scan");
  BOOST_REQUIRE(r.items.size() == 1u);
  BOOST_TEST(r.items[0].value == "v2");
}

BOOST_AUTO_TEST_CASE(tombstones) {
  testutil::TempDir dir;
  Options opts;
  opts.disable_auto_compaction = true;
  opts.sync_mode = SyncMode::kNever;
  int64_t live;
  {
    auto db = OpenDB(dir.path(), opts);
    for (std::string k : {"a", "b", "c"}) Must(db->Put(k, "v" + k), "Put");
    Must(db->Flush(), "Flush");
    Must(db->Delete("b"), "Delete");
    Must(db->Flush(), "Flush");
    Must(db->Compact(), "Compact");
    Stats s = db->GetStats();
    BOOST_TEST(s.tables == 1);
    BOOST_TEST(s.table_entries == 2);
    std::string v;
    BOOST_TEST(db->Get("b", &v).Is(Code::kNotFound));
    CheckGet(*db, "a", "va");
    CheckGet(*db, "c", "vc");
    Must(db->Delete("a"), "Delete");
    Must(db->Delete("c"), "Delete");
    Must(db->Compact(), "Compact all deleted");
    s = db->GetStats();
    BOOST_TEST(s.tables == 0);
    BOOST_TEST(s.tables_per_tier.empty());
    live = s.tables;
    Must(db->Close(), "Close");
  }
  BOOST_TEST(testutil::CountFiles(dir.path(), ".sst") == live);
}

BOOST_AUTO_TEST_CASE(manual) {
  testutil::TempDir dir;
  Options opts;
  opts.disable_auto_compaction = true;
  opts.sync_mode = SyncMode::kNever;
  {
    auto db = OpenDB(dir.path(), opts);
    const int rounds = 5, keys = 50;
    for (int r = 0; r < rounds; r++) {
      for (int i = 0; i < keys; i++) {
        if (i % 2 == 1 && r != 0 && r != 3) continue;
        Must(db->Put(Fmt("key%02d", i), Fmt("r%d", r)), "Put");
      }
      Must(db->Flush(), "Flush");
    }
    Stats s = db->GetStats();
    BOOST_TEST(s.tables == rounds);
    BOOST_TEST(s.compactions == 0u);
    Must(db->Compact(), "Compact");
    s = db->GetStats();
    BOOST_TEST(s.tables == 1);
    BOOST_TEST(s.compactions == 1u);
    BOOST_TEST(s.compaction_bytes_written > 0u);
    for (int i = 0; i < keys; i++) CheckGet(*db, Fmt("key%02d", i), i % 2 == 1 ? "r3" : "r4");
    Must(db->Close(), "Close");
  }
  testutil::TempDir dir2;
  auto db = OpenDB(dir2.path(), opts);
  Must(db->Compact(), "Compact on empty DB");
  Must(db->Close(), "Close");
  BOOST_TEST(db->Compact().Is(Code::kClosed));
}

BOOST_AUTO_TEST_CASE(concurrent) {
  testutil::TempDir dir;
  Options opts;
  opts.memtable_size = 32 << 10;
  opts.tier_fanout = 2;
  opts.sync_mode = SyncMode::kNever;
  auto db = OpenDB(dir.path(), opts);
  const int writers = 4, readers = 4, keys_per_writer = 200;
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
  const std::string pad(200, 'x');
  auto value_of = [&](int version) { return Fmt("%06d", version) + pad; };
  std::vector<std::vector<int>> last(writers, std::vector<int>(keys_per_writer));
  std::atomic<int> errors{0};
  std::vector<std::thread> ws, rs;
  for (int w = 0; w < writers; w++) {
    ws.emplace_back([&, w] {
      for (int version = 1;; version++) {
        for (int i = 0; i < keys_per_writer; i++) {
          if (!db->Put(Fmt("w%d-k%03d", w, i), value_of(version)).ok()) {
            errors++;
            return;
          }
          last[w][i] = version;
        }
        if (std::chrono::steady_clock::now() > deadline) return;
      }
    });
  }
  std::atomic<bool> stop{false};
  for (int r = 0; r < readers; r++) {
    rs.emplace_back([&] {
      for (int n = 1; !stop; n++) {
        std::string v;
        Status s = db->Get(Fmt("w%d-k%03d", n % writers, n % keys_per_writer), &v);
        if (!s.ok() && !s.Is(Code::kNotFound)) {
          errors++;
          return;
        }
        ScanOptions o;
        o.start = Fmt("w%d-", n % writers);
        o.limit = 50;
        ScanResult res;
        if (!db->Scan(o, &res).ok()) {
          errors++;
          return;
        }
      }
    });
  }
  for (auto& t : ws) t.join();
  stop = true;
  for (auto& t : rs) t.join();
  BOOST_TEST(errors.load() == 0);
  for (int w = 0; w < writers; w++) {
    for (int i = 0; i < keys_per_writer; i++) {
      CheckGet(*db, Fmt("w%d-k%03d", w, i), value_of(last[w][i]));
    }
  }
  BOOST_TEST(db->GetStats().compactions > 0u);
}

BOOST_AUTO_TEST_CASE(close_aborts) {
  testutil::TempDir dir;
  Options opts;
  opts.disable_auto_compaction = true;
  opts.sync_mode = SyncMode::kNever;
  opts.memtable_size = 256 << 10;
  const int total = 50000;
  const std::string val(100, 'x');
  {
    auto db = OpenDB(dir.path(), opts);
    for (int i = 0; i < total; i++) {
      Must(db->Put(Fmt("key%06d", i), val), "Put");
      if (i % 10000 == 9999) Must(db->Flush(), "Flush");
    }
    BOOST_TEST(db->GetStats().tables >= 2);
    auto res = std::async(std::launch::async, [&] { return db->Compact(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    Must(db->Close(), "Close");
    Status s = res.get();
    BOOST_TEST((s.ok() || s.Is(Code::kClosed)), s.ToString());
  }
  auto db = OpenDB(dir.path(), opts);
  for (int i = 0; i < total; i += 97) CheckGet(*db, Fmt("key%06d", i), val);
  Must(db->Compact(), "Compact after reopen");
  CheckGet(*db, "key000001", val);
}

BOOST_AUTO_TEST_SUITE_END()
