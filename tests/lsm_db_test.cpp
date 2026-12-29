#include <boost/test/unit_test.hpp>

#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <future>
#include <thread>

#include "lsm/db.h"
#include "lsm/file.h"
#include "test_util.h"

using namespace lsm;
using testutil::Fmt;
using testutil::OpenDB;

namespace {

std::string Key(int i) { return Fmt("key%08d", i); }

void Must(const Status& s, const char* what) { BOOST_REQUIRE_MESSAGE(s.ok(), what << ": " << s.ToString()); }

std::string MustGet(DB& db, const std::string& key) {
  std::string v;
  Status s = db.Get(key, &v);
  BOOST_REQUIRE_MESSAGE(s.ok(), "Get(" << key << "): " << s.ToString());
  return v;
}

bool IsNotFound(DB& db, const std::string& key) {
  std::string v;
  return db.Get(key, &v).Is(Code::kNotFound);
}

struct ReadCounts {
  uint64_t probes, checks, negatives, false_pos, reads;
};

ReadCounts ReadDelta(const Stats& a, const Stats& b) {
  return {b.table_probes - a.table_probes, b.bloom_checks - a.bloom_checks,
          b.bloom_negatives - a.bloom_negatives, b.bloom_false_positives - a.bloom_false_positives,
          b.table_block_reads - a.table_block_reads};
}

}  // namespace

BOOST_AUTO_TEST_SUITE(db)

BOOST_AUTO_TEST_CASE(basic) {
  testutil::TempDir dir;
  auto db = OpenDB(dir.path());
  Must(db->Put("k1", "v1"), "Put");
  BOOST_TEST(MustGet(*db, "k1") == "v1");
  Must(db->Put("k1", "v2"), "overwrite");
  BOOST_TEST(MustGet(*db, "k1") == "v2");
  Must(db->Delete("k1"), "Delete");
  BOOST_TEST(IsNotFound(*db, "k1"));
  Must(db->Delete("never-existed"), "Delete missing");
  Must(db->Put("empty", ""), "Put empty");
  std::string v = "junk";
  BOOST_TEST(db->Get("empty", &v).ok());
  BOOST_TEST(v.empty());
  std::string bin("a\0b", 3);
  Must(db->Put(bin, std::string("\0\xff", 2)), "Put binary");
  BOOST_TEST(MustGet(*db, bin) == std::string("\0\xff", 2));
}

BOOST_AUTO_TEST_CASE(validation) {
  testutil::TempDir dir;
  auto db = OpenDB(dir.path());
  std::string v;
  BOOST_TEST(db->Get("", &v).Is(Code::kEmptyKey));
  BOOST_TEST(db->Put("", "v").Is(Code::kEmptyKey));
  BOOST_TEST(db->Delete("").Is(Code::kEmptyKey));
  Batch b;
  b.Put("", "v");
  BOOST_TEST(db->Write(b).Is(Code::kEmptyKey));

  std::string big_key(kMaxKeySize + 1, 'k');
  BOOST_TEST(db->Get(big_key, &v).Is(Code::kKeyTooLarge));
  BOOST_TEST(db->Put(big_key, "v").Is(Code::kKeyTooLarge));
  BOOST_TEST(db->Delete(big_key).Is(Code::kKeyTooLarge));
  std::string max_key(kMaxKeySize, 'k');
  BOOST_TEST(db->Put(max_key, "v").ok());

  std::string big_val(kMaxValueSize + 1, '\0');
  BOOST_TEST(db->Put("big", big_val).Is(Code::kValueTooLarge));
  Batch bb;
  bb.Put("big", big_val);
  BOOST_TEST(db->Write(bb).Is(Code::kValueTooLarge));
}

BOOST_AUTO_TEST_CASE(batch_all_or_nothing) {
  testutil::TempDir dir;
  auto db = OpenDB(dir.path());
  Batch b;
  b.Put("a1", "x");
  b.Put("", "bad");
  b.Put("a3", "y");
  BOOST_TEST(db->Write(b).Is(Code::kEmptyKey));
  BOOST_TEST(IsNotFound(*db, "a1"));
  BOOST_TEST(IsNotFound(*db, "a3"));
  BOOST_TEST(db->Write(Batch()).ok());
}

BOOST_AUTO_TEST_CASE(closed_errors) {
  testutil::TempDir dir;
  auto db = OpenDB(dir.path());
  Must(db->Put("k", "v"), "Put");
  Must(db->Close(), "Close");
  std::string v;
  BOOST_TEST(db->Get("k", &v).Is(Code::kClosed));
  BOOST_TEST(db->Put("k", "v").Is(Code::kClosed));
  BOOST_TEST(db->Delete("k").Is(Code::kClosed));
  Batch b;
  b.Put("k", "v");
  BOOST_TEST(db->Write(b).Is(Code::kClosed));
  BOOST_TEST(db->Write(Batch()).Is(Code::kClosed));
  ScanResult r;
  BOOST_TEST(db->Scan({}, &r).Is(Code::kClosed));
  BOOST_TEST(db->Flush().Is(Code::kClosed));
  BOOST_TEST(db->Compact().Is(Code::kClosed));
  BOOST_TEST(db->Close().Is(Code::kClosed));
  db->SetBloomEnabled(false);
  BOOST_TEST(!db->BloomEnabled());
  Stats s = db->GetStats();
  BOOST_TEST(s.puts == 1u);
  BOOST_TEST(!s.bloom_enabled);
  BOOST_TEST(s.memtable_entries == 1);
}

BOOST_AUTO_TEST_CASE(batch_atomicity_and_order) {
  testutil::TempDir dir;
  auto db = OpenDB(dir.path());
  Batch seed;
  seed.Put("a", "0");
  seed.Put("b", "0");
  Must(db->Write(seed), "seed");

  std::atomic<bool> stop{false};
  std::atomic<int> errors{0};
  std::thread writer([&] {
    for (int i = 1; i <= 500; i++) {
      Batch b;
      b.Put("a", std::to_string(i));
      b.Put("b", std::to_string(i));
      if (!db->Write(b).ok()) {
        errors++;
        break;
      }
    }
    stop = true;
  });
  std::vector<std::thread> readers;
  for (int r = 0; r < 3; r++) {
    readers.emplace_back([&] {
      while (!stop) {
        ScanOptions o;
        o.start = "a";
        o.end = "c";
        ScanResult res;
        if (!db->Scan(o, &res).ok() || res.items.size() != 2 ||
            res.items[0].value != res.items[1].value) {
          errors++;
          return;
        }
      }
    });
  }
  writer.join();
  for (auto& t : readers) t.join();
  BOOST_TEST(errors.load() == 0);

  Batch b;
  b.Put("x", "1");
  b.Put("x", "2");
  b.Delete("y");
  b.Put("y", "z");
  b.Put("w", "1");
  b.Delete("w");
  Must(db->Write(b), "ordered batch");
  BOOST_TEST(MustGet(*db, "x") == "2");
  BOOST_TEST(MustGet(*db, "y") == "z");
  BOOST_TEST(IsNotFound(*db, "w"));
}

BOOST_AUTO_TEST_CASE(stats_counters) {
  testutil::TempDir dir;
  auto db = OpenDB(dir.path());
  Stats s = db->GetStats();
  BOOST_TEST(s.tables_per_tier.empty());
  BOOST_TEST(s.sync_mode == "always");
  BOOST_TEST(s.auto_compaction);
  BOOST_TEST(s.tables == 0);
  BOOST_TEST(s.bloom_enabled);

  for (int i = 0; i < 3; i++) Must(db->Put(Key(i), "v"), "Put");
  Must(db->Delete(Key(0)), "Delete");
  Batch b;
  b.Put(Key(10), "a");
  b.Put(Key(11), "b");
  b.Delete(Key(1));
  Must(db->Write(b), "Write");
  for (int i = 0; i < 2; i++) MustGet(*db, Key(2));
  ScanResult r;
  Must(db->Scan({}, &r), "Scan");
  Must(db->Scan({}, &r), "Scan");

  s = db->GetStats();
  BOOST_TEST(s.puts == 5u);
  BOOST_TEST(s.deletes == 2u);
  BOOST_TEST(s.batches == 5u);
  BOOST_TEST(s.gets == 2u);
  BOOST_TEST(s.scans == 2u);
  BOOST_TEST(s.write_groups == 5u);
  BOOST_TEST(s.wal_bytes > 0u);
  BOOST_TEST(s.wal_syncs > 0u);
  BOOST_TEST(s.memtable_entries == 5);
}

BOOST_AUTO_TEST_CASE(flush_and_reopen) {
  testutil::TempDir dir;
  {
    auto db = OpenDB(dir.path());
    for (int i = 0; i < 1000; i++) Must(db->Put(Key(i), Fmt("v%d", i)), "Put");
    Must(db->Flush(), "Flush");
    Stats s = db->GetStats();
    BOOST_TEST(s.tables >= 1);
    BOOST_TEST(s.immutable_memtables == 0);
    BOOST_TEST(s.memtable_entries == 0);
    BOOST_TEST(s.flushes >= 1u);
    Must(db->Close(), "Close");
  }
  auto db = OpenDB(dir.path());
  for (int i = 0; i < 1000; i++) BOOST_REQUIRE(MustGet(*db, Key(i)) == Fmt("v%d", i));
}

BOOST_AUTO_TEST_CASE(reopen_without_flush_replays_wal) {
  testutil::TempDir dir;
  {
    auto db = OpenDB(dir.path());
    for (int i = 0; i < 50; i++) Must(db->Put(Key(i), Fmt("w%d", i)), "Put");
    Must(db->Close(), "Close");
  }
  auto db = OpenDB(dir.path());
  for (int i = 0; i < 50; i++) BOOST_REQUIRE(MustGet(*db, Key(i)) == Fmt("w%d", i));
  BOOST_TEST(db->GetStats().flushes == 1u);
  BOOST_TEST(testutil::CountFiles(dir.path(), ".log") == 1);
}

BOOST_AUTO_TEST_CASE(crash_without_close_replays_wal) {
  // A forked child writes with SyncMode::kAlways and exits without Close; the
  // parent then reopens the directory and must see every acknowledged write.
  testutil::TempDir dir;
  pid_t pid = fork();
  BOOST_REQUIRE(pid >= 0);
  if (pid == 0) {
    std::unique_ptr<DB> db;
    if (!DB::Open(dir.path(), {}, &db).ok()) _exit(1);
    for (int i = 0; i < 200; i++) {
      if (!db->Put(Key(i), Fmt("c%d", i)).ok()) _exit(2);
    }
    _exit(0);  // no Close, no destructors
  }
  int status = 0;
  waitpid(pid, &status, 0);
  BOOST_REQUIRE(WIFEXITED(status));
  BOOST_REQUIRE(WEXITSTATUS(status) == 0);
  auto db = OpenDB(dir.path());
  for (int i = 0; i < 200; i++) BOOST_REQUIRE(MustGet(*db, Key(i)) == Fmt("c%d", i));
}

BOOST_AUTO_TEST_CASE(rotation_under_load) {
  testutil::TempDir dir;
  Options opts;
  opts.memtable_size = 64 << 10;
  opts.disable_auto_compaction = true;
  const std::string value(100, 'x');
  const int total = 20000;
  auto check = [&](DB& d) {
    for (int i = 0; i < total; i++) {
      std::string v = MustGet(d, Key(i));
      BOOST_REQUIRE(v.rfind(Fmt("%05d:", i), 0) == 0);
      BOOST_REQUIRE(v.size() == 6 + value.size());
    }
  };
  {
    auto db = OpenDB(dir.path(), opts);
    for (int start = 0; start < total; start += 100) {
      Batch b;
      for (int i = start; i < start + 100; i++) b.Put(Key(i), Fmt("%05d:", i) + value);
      Must(db->Write(b), "Write");
    }
    Must(db->Flush(), "Flush");
    BOOST_TEST(db->GetStats().tables >= 2);
    check(*db);
    Must(db->Close(), "Close");
  }
  auto db = OpenDB(dir.path(), opts);
  check(*db);
}

BOOST_AUTO_TEST_CASE(overwrite_heavy_rotation) {
  // Overwriting a few keys keeps the accounted size flat; the arena guard still rotates.
  testutil::TempDir dir;
  Options opts;
  opts.memtable_size = 64 << 10;
  opts.sync_mode = SyncMode::kNever;
  auto db = OpenDB(dir.path(), opts);
  const std::string value(1000, 'v');
  for (int i = 0; i < 5000; i++) Must(db->Put(Key(i % 4), value + std::to_string(i)), "Put");
  BOOST_TEST(db->GetStats().flushes >= 1u);
  BOOST_TEST(MustGet(*db, Key(3)) == value + "4999");
}

BOOST_AUTO_TEST_CASE(wal_torn_tail) {
  const int n = 100;
  Options opts;
  opts.memtable_size = 64 << 20;
  auto write_keys = [&](const std::string& dir) {
    auto db = OpenDB(dir, opts);
    for (int i = 0; i < n; i++) Must(db->Put(Key(i), "val"), "Put");
    Must(db->Close(), "Close");
  };
  auto find_log = [&](const std::string& dir) {
    std::string best;
    off_t best_size = 0;
    for (const std::string& p : testutil::Glob(dir, ".log")) {
      struct stat st;
      stat(p.c_str(), &st);
      if (st.st_size > best_size) {
        best = p;
        best_size = st.st_size;
      }
    }
    BOOST_REQUIRE(!best.empty());
    return best;
  };
  auto verify = [&](const std::string& dir) {
    auto db = OpenDB(dir, opts);
    for (int i = 0; i < n - 1; i++) MustGet(*db, Key(i));
    BOOST_TEST(IsNotFound(*db, Key(n - 1)));
  };
  {
    testutil::TempDir dir;
    write_keys(dir.path());
    std::string p = find_log(dir.path());
    std::string raw = testutil::ReadFile(p);
    BOOST_REQUIRE(truncate(p.c_str(), raw.size() - 3) == 0);
    verify(dir.path());
  }
  {
    testutil::TempDir dir;
    write_keys(dir.path());
    std::string p = find_log(dir.path());
    std::string raw = testutil::ReadFile(p);
    raw.back() ^= '\xff';
    testutil::WriteFile(p, raw);
    verify(dir.path());
  }
}

BOOST_AUTO_TEST_CASE(orphan_cleanup) {
  testutil::TempDir dir;
  {
    auto db = OpenDB(dir.path());
    Must(db->Put("k", "v"), "Put");
    Must(db->Close(), "Close");
  }
  std::string orphan = dir.Sub("000999.sst"), tmp = dir.Sub("MANIFEST.tmp");
  testutil::WriteFile(orphan, "garbage");
  testutil::WriteFile(tmp, "partial");
  auto db = OpenDB(dir.path());
  BOOST_TEST(!FileExists(orphan));
  BOOST_TEST(!FileExists(tmp));
  BOOST_TEST(db->GetStats().next_file_num > 999u);
  BOOST_TEST(MustGet(*db, "k") == "v");
}

BOOST_AUTO_TEST_CASE(corrupt_manifest) {
  {
    testutil::TempDir dir;
    {
      auto db = OpenDB(dir.path());
      Must(db->Put("k", "v"), "Put");
      Must(db->Close(), "Close");
    }
    testutil::WriteFile(dir.Sub("MANIFEST"), "{not json");
    std::unique_ptr<DB> db;
    BOOST_TEST(DB::Open(dir.path(), {}, &db).Is(Code::kCorrupt));
  }
  {
    testutil::TempDir dir;
    {
      auto db = OpenDB(dir.path());
      Must(db->Put("k", "v"), "Put");
      Must(db->Flush(), "Flush");
      Must(db->Close(), "Close");
    }
    auto ssts = testutil::Glob(dir.path(), ".sst");
    BOOST_REQUIRE(!ssts.empty());
    for (const auto& p : ssts) unlink(p.c_str());
    std::unique_ptr<DB> db;
    BOOST_TEST(DB::Open(dir.path(), {}, &db).Is(Code::kCorrupt));
    // A failed Open releases the directory lock.
    std::unique_ptr<DirLock> l;
    BOOST_TEST(DirLock::Acquire(dir.path(), &l).ok());
  }
}

BOOST_AUTO_TEST_CASE(locked) {
  testutil::TempDir dir;
  auto db1 = OpenDB(dir.path());
  std::unique_ptr<DB> db2;
  BOOST_TEST(DB::Open(dir.path(), {}, &db2).Is(Code::kLocked));
  Must(db1->Close(), "Close");
  auto db3 = OpenDB(dir.path());
  Must(db3->Close(), "Close");
}

BOOST_AUTO_TEST_CASE(bloom) {
  testutil::TempDir dir;
  Options opts;
  opts.disable_auto_compaction = true;
  auto db = OpenDB(dir.path(), opts);
  for (int c = 0; c < 4; c++) {
    for (int i = c; i < 2000; i += 4) Must(db->Put(Key(2 * i), Fmt("val%d", i)), "Put");
    Must(db->Flush(), "Flush");
  }
  BOOST_REQUIRE(db->GetStats().tables == 4);

  std::vector<std::string> absent, present, present_want;
  for (int i = 0; i < 500; i++) {
    absent.push_back(Key(2 * i + 1));
    present.push_back(Key(2 * i));
    present_want.push_back(Fmt("val%d", i));
  }
  auto lookup = [&](const std::vector<std::string>& keys, ReadCounts* d) {
    Stats before = db->GetStats();
    std::vector<std::string> out;
    for (const auto& k : keys) {
      std::string v;
      Status s = db->Get(k, &v);
      if (s.Is(Code::kNotFound)) {
        out.push_back("<nf>");
      } else {
        BOOST_REQUIRE(s.ok());
        out.push_back(v);
      }
    }
    *d = ReadDelta(before, db->GetStats());
    return out;
  };

  db->SetBloomEnabled(false);
  BOOST_TEST(!db->BloomEnabled());
  BOOST_TEST(!db->GetStats().bloom_enabled);
  ReadCounts off_abs, off_pres, on_abs, on_pres;
  auto off_a = lookup(absent, &off_abs);
  auto off_p = lookup(present, &off_pres);
  BOOST_TEST(off_abs.checks == 0u);
  BOOST_TEST(off_pres.checks == 0u);
  BOOST_TEST(off_abs.reads == off_abs.probes);
  BOOST_TEST(off_pres.reads == off_pres.probes);

  db->SetBloomEnabled(true);
  BOOST_TEST(db->GetStats().bloom_enabled);
  auto on_a = lookup(absent, &on_abs);
  auto on_p = lookup(present, &on_pres);
  for (size_t i = 0; i < absent.size(); i++) {
    BOOST_REQUIRE(on_a[i] == "<nf>");
    BOOST_REQUIRE(off_a[i] == "<nf>");
  }
  BOOST_TEST((off_p == present_want));
  BOOST_TEST((on_p == present_want));
  BOOST_TEST(on_abs.checks == on_abs.probes);
  BOOST_TEST(on_abs.negatives > 0u);
  BOOST_TEST(on_abs.false_pos == on_abs.reads);
  BOOST_TEST(on_abs.reads < off_abs.reads);
}

BOOST_AUTO_TEST_CASE(bloom_disabled_by_options) {
  testutil::TempDir dir;
  Options opts;
  opts.disable_auto_compaction = true;
  opts.bloom_bits_per_key = -1;
  auto db = OpenDB(dir.path(), opts);
  for (int i = 0; i < 100; i++) Must(db->Put(Key(2 * i), "v"), "Put");
  Must(db->Flush(), "Flush");
  Stats before = db->GetStats();
  for (int i = 0; i < 100; i++) BOOST_REQUIRE(IsNotFound(*db, Key(2 * i + 1)));
  BOOST_TEST(ReadDelta(before, db->GetStats()).checks == 0u);
}

BOOST_AUTO_TEST_CASE(close_wakes_stalled_writers) {
  testutil::TempDir dir;
  Options opts;
  opts.l0_stop_writes = 1;
  opts.tier_fanout = 4;
  auto db = OpenDB(dir.path(), opts);
  Must(db->Put("a", "1"), "Put a");
  Must(db->Flush(), "Flush");
  auto result = std::async(std::launch::async, [&] { return db->Put("b", "2"); });
  BOOST_TEST((result.wait_for(std::chrono::milliseconds(200)) == std::future_status::timeout));
  Must(db->Close(), "Close");
  BOOST_REQUIRE((result.wait_for(std::chrono::seconds(2)) == std::future_status::ready));
  BOOST_TEST(result.get().Is(Code::kClosed));
  BOOST_TEST(db->GetStats().write_stalls >= 1u);
}

BOOST_AUTO_TEST_CASE(sync_modes) {
  for (SyncMode mode : {SyncMode::kInterval, SyncMode::kNever}) {
    BOOST_TEST_CONTEXT(SyncModeName(mode)) {
      testutil::TempDir dir;
      Options opts;
      opts.sync_mode = mode;
      opts.sync_interval = std::chrono::milliseconds(10);
      {
        auto db = OpenDB(dir.path(), opts);
        for (int i = 0; i < 10; i++) Must(db->Put(Key(i), "v"), "Put");
        if (mode == SyncMode::kInterval) {
          uint64_t before = db->GetStats().wal_syncs;
          BOOST_TEST(testutil::WaitFor([&] { return db->GetStats().wal_syncs > before; },
                                       std::chrono::seconds(2)));
        } else {
          BOOST_TEST(db->GetStats().wal_syncs == 0u);
        }
        BOOST_TEST(db->GetStats().sync_mode == SyncModeName(mode));
        Must(db->Close(), "Close");
      }
      auto db = OpenDB(dir.path(), opts);
      for (int i = 0; i < 10; i++) MustGet(*db, Key(i));
    }
  }
}

BOOST_AUTO_TEST_CASE(group_commit_shares_fsyncs) {
  testutil::TempDir dir;
  auto db = OpenDB(dir.path());  // SyncMode::kAlways
  const int threads = 16, per = 100;
  std::vector<std::thread> ts;
  std::atomic<int> errors{0};
  for (int t = 0; t < threads; t++) {
    ts.emplace_back([&, t] {
      for (int i = 0; i < per; i++) {
        if (!db->Put(Fmt("g%02d-%04d", t, i), "v").ok()) errors++;
      }
    });
  }
  for (auto& t : ts) t.join();
  BOOST_TEST(errors.load() == 0);
  Stats s = db->GetStats();
  BOOST_TEST(s.batches == static_cast<uint64_t>(threads * per));
  BOOST_TEST(s.write_groups <= s.batches);
  BOOST_TEST(s.wal_syncs == s.write_groups);
  BOOST_TEST_MESSAGE("write groups " << s.write_groups << " for " << s.batches << " batches");
}

BOOST_AUTO_TEST_CASE(concurrency) {
  testutil::TempDir dir;
  Options opts;
  opts.memtable_size = 32 << 10;
  opts.tier_fanout = 2;
  opts.sync_mode = SyncMode::kNever;
  auto db = OpenDB(dir.path(), opts);
  const int writers = 4, keys_per = 300, rounds = 20;
  auto key = [](int w, int k) { return Fmt("w%d-%05d", w, k); };
  std::atomic<bool> stop{false};
  std::atomic<int> errors{0};
  std::vector<std::thread> bg;
  bg.emplace_back([&] {
    while (!stop) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      if (!db->Flush().ok()) {
        errors++;
        return;
      }
    }
  });
  for (int r = 0; r < 4; r++) {
    bg.emplace_back([&, r] {
      for (int i = 0; !stop; i++) {
        std::string v;
        Status s = db->Get(key(r % writers, i % keys_per), &v);
        if (!s.ok() && !s.Is(Code::kNotFound)) {
          errors++;
          return;
        }
        ScanOptions o;
        o.start = Fmt("w%d-", i % writers);
        o.limit = 5;
        ScanResult res;
        if (!db->Scan(o, &res).ok()) {
          errors++;
          return;
        }
        for (size_t j = 1; j < res.items.size(); j++) {
          if (res.items[j - 1].key >= res.items[j].key) {
            errors++;
            return;
          }
        }
      }
    });
  }
  std::vector<std::thread> ws;
  for (int w = 0; w < writers; w++) {
    ws.emplace_back([&, w] {
      for (int round = 0; round < rounds; round++) {
        for (int k = 0; k < keys_per; k++) {
          if (!db->Put(key(w, k), Fmt("r%d", round)).ok()) {
            errors++;
            return;
          }
        }
      }
    });
  }
  for (auto& t : ws) t.join();
  stop = true;
  for (auto& t : bg) t.join();
  BOOST_TEST(errors.load() == 0);

  std::string want = Fmt("r%d", rounds - 1);
  for (int w = 0; w < writers; w++) {
    for (int k = 0; k < keys_per; k++) BOOST_REQUIRE(MustGet(*db, key(w, k)) == want);
    ScanOptions o;
    o.prefix = Fmt("w%d-", w);
    o.limit = 1000;
    ScanResult res;
    Must(db->Scan(o, &res), "prefix scan");
    BOOST_TEST(res.items.size() == static_cast<size_t>(keys_per));
  }
  Must(db->Close(), "Close");
}

BOOST_AUTO_TEST_CASE(flush_returns_after_old_wal_is_deleted) {
  testutil::TempDir dir;
  auto db = OpenDB(dir.path());
  for (int i = 0; i < 100; i++) {
    Must(db->Put(Key(i), "v"), "Put");
    Must(db->Flush(), "Flush");
    BOOST_REQUIRE_MESSAGE(testutil::CountFiles(dir.path(), ".log") == 1, "round " << i);
  }
}

Options InlineOptions() {
  Options opts;
  opts.inline_background = true;
  opts.memtable_size = 512;
  opts.tier_fanout = 3;
  return opts;
}

BOOST_AUTO_TEST_CASE(inline_mode_flushes_and_compacts) {
  testutil::TempDir dir;
  const int n = 600;
  std::string value(40, 'x');
  {
    auto db = OpenDB(dir.path(), InlineOptions());
    for (int i = 0; i < n; i++) Must(db->Put(Key(i % 200), value + std::to_string(i)), "Put");
    for (int i = 0; i < 200; i += 3) Must(db->Delete(Key(i)), "Delete");
    Stats st = db->GetStats();
    BOOST_TEST(st.flushes > 0u);
    BOOST_TEST(st.compactions > 0u);
    BOOST_TEST(st.immutable_memtables == 0);
    for (int i = 0; i < 200; i++) {
      if (i % 3 == 0) {
        BOOST_TEST(IsNotFound(*db, Key(i)));
      } else {
        int last = n - 200 + i;  // the last put of key i
        BOOST_TEST(MustGet(*db, Key(i)) == value + std::to_string(last));
      }
    }
    Must(db->Flush(), "Flush");
    BOOST_TEST(testutil::CountFiles(dir.path(), ".log") == 1);
    Must(db->Compact(), "Compact");
    Must(db->Close(), "Close");
  }
  auto db = OpenDB(dir.path(), InlineOptions());
  for (int i = 0; i < 200; i++) {
    if (i % 3 == 0) {
      BOOST_TEST(IsNotFound(*db, Key(i)));
    } else {
      BOOST_TEST(MustGet(*db, Key(i)) == value + std::to_string(n - 200 + i));
    }
  }
}

BOOST_AUTO_TEST_CASE(inline_mode_rejects_interval_sync) {
  testutil::TempDir dir;
  Options opts = InlineOptions();
  opts.sync_mode = SyncMode::kInterval;
  std::unique_ptr<DB> db;
  Status s = DB::Open(dir.path(), opts, &db);
  BOOST_TEST(s.Is(Code::kInvalidArgument));
  BOOST_TEST(!db);
}

BOOST_AUTO_TEST_CASE(inline_mode_with_batches_and_concurrent_callers) {
  testutil::TempDir dir;
  auto db = OpenDB(dir.path(), InlineOptions());
  const int threads = 4, per = 150;
  std::atomic<int> errors{0};
  std::vector<std::thread> ts;
  for (int t = 0; t < threads; t++) {
    ts.emplace_back([&, t] {
      for (int i = 0; i < per; i++) {
        Batch b;
        b.Put(Fmt("t%d-%04d", t, i), std::string(30, 'a' + t));
        b.Put(Fmt("t%d-last", t), Fmt("%d", i));
        if (!db->Write(b).ok()) errors++;
        if (i % 50 == 49 && !db->Flush().ok()) errors++;
      }
    });
  }
  for (auto& t : ts) t.join();
  BOOST_TEST(errors.load() == 0);
  for (int t = 0; t < threads; t++) {
    for (int i = 0; i < per; i++) {
      BOOST_REQUIRE(MustGet(*db, Fmt("t%d-%04d", t, i)) == std::string(30, 'a' + t));
    }
    BOOST_TEST(MustGet(*db, Fmt("t%d-last", t)) == Fmt("%d", per - 1));
  }
  Must(db->Close(), "Close");
}

BOOST_AUTO_TEST_CASE(inline_mode_never_waits_on_an_l0_limit_it_cannot_fix) {
  // The limit is below the fanout, so no compaction ever brings L0 under it. A background
  // thread would stall forever; inline mode must carry on.
  for (bool compaction_off : {false, true}) {
    testutil::TempDir dir;
    Options opts = InlineOptions();
    opts.disable_auto_compaction = compaction_off;
    opts.l0_stop_writes = 1;
    opts.tier_fanout = 8;
    auto db = OpenDB(dir.path(), opts);
    for (int i = 0; i < 100; i++) Must(db->Put(Key(i), std::string(40, 'v')), "Put");
    for (int i = 0; i < 100; i++) BOOST_REQUIRE(MustGet(*db, Key(i)) == std::string(40, 'v'));
  }
}

BOOST_AUTO_TEST_CASE(destructor_closes) {
  testutil::TempDir dir;
  {
    auto db = OpenDB(dir.path());
    Must(db->Put("k", "v"), "Put");
  }
  auto db = OpenDB(dir.path());
  BOOST_TEST(MustGet(*db, "k") == "v");
}

BOOST_AUTO_TEST_SUITE_END()
