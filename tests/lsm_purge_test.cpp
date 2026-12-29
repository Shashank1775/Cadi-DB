#include <sys/stat.h>
#include <unistd.h>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <thread>

#include "lsm/bloom.h"
#include "lsm/coding.h"
#include "lsm/crc32c.h"
#include "lsm/db.h"
#include "lsm/db_impl.h"
#include "lsm/manifest.h"
#include "lsm/wal.h"
#include "test_util.h"

namespace lsm {

// DBTestPeer reaches the engine's internals for the tests that need to build a state the
// public API cannot (a mark without its purge, a pinned reader).
struct DBTestPeer {
  using Result = DB::Impl::RewriteResult;
  static DB::Impl& I(DB& db) { return *db.impl_; }

  static std::shared_ptr<const void> Pin(DB& db) { return I(db).PinSnapshot(); }

  // Mark writes purge marks to the WAL and nothing else.
  static Status Mark(DB& db, const std::vector<std::string>& keys) {
    Batch b;
    for (const std::string& k : keys) b.PurgeMark(k);
    Writer w;
    w.batch = &b;
    w.force_sync = true;
    return I(db).SubmitWrite(&w);
  }

  static std::vector<ManifestPurge> Pending(DB& db) {
    std::lock_guard l(I(db).manifest_mu_);
    return I(db).purges_;
  }

  // Rewrite runs the rewrite of all pending purges by itself, as Purge does under the
  // compaction lock.
  static Status Check(DB& db, const Result& r,
                      const std::vector<std::string>& logs) {
    return I(db).CheckPurged(r, logs);
  }

  static Status Rewrite(DB& db) {
    std::lock_guard l(I(db).compact_mu_);
    DB::Impl::RewriteResult r;
    return I(db).RewritePending(&r);
  }
};

}  // namespace lsm

using namespace lsm;
using testutil::Fmt;
using testutil::OpenDB;

namespace {

void Must(const Status& s, const char* what) {
  BOOST_REQUIRE_MESSAGE(s.ok(), what << ": " << s.ToString());
}

// Rng makes unique-looking tokens, so that a byte match in a file cannot be a coincidence.
class Rng {
 public:
  explicit Rng(uint64_t seed) : s_(seed * 0x9E3779B97F4A7C15ull + 12345) {}
  uint64_t Next() {
    uint64_t z = (s_ += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  std::string Token() { return Fmt("%016llx", static_cast<unsigned long long>(Next())); }
  uint64_t Below(uint64_t n) { return Next() % n; }

 private:
  uint64_t s_;
};

std::string NewKey(Rng& r) { return "pk-" + r.Token() + "-" + r.Token(); }
std::string NewValue(Rng& r) { return "pv-" + r.Token() + "-" + r.Token() + std::string(40, 'x'); }

// RawFiles reads every file of the directory.
std::map<std::string, std::string> RawFiles(const std::string& dir) {
  std::map<std::string, std::string> out;
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    out[e.path().filename().string()] = testutil::ReadFile(e.path().string());
  }
  return out;
}

std::string Hex(const std::string& s) {
  std::string out;
  for (char c : s) out += Fmt("%02x", static_cast<unsigned>(static_cast<uint8_t>(c)));
  return out;
}

// FilesWith returns the names of the files (MANIFEST.tmp included) whose bytes contain
// needle or its lowercase hex form, which is how a pending purge stores a key.
std::vector<std::string> FilesWith(const std::string& dir, const std::string& needle) {
  std::vector<std::string> out;
  const std::string hex = Hex(needle);
  for (const auto& [name, data] : RawFiles(dir)) {
    if (data.find(needle) != std::string::npos || data.find(hex) != std::string::npos) {
      out.push_back(name);
    }
  }
  return out;
}

void RequireAbsent(const std::string& dir, const std::string& needle, const char* what) {
  std::vector<std::string> in = FilesWith(dir, needle);
  BOOST_REQUIRE_MESSAGE(in.empty(), what << ": raw bytes still in " << in.size() << " file(s), first "
                                         << (in.empty() ? std::string() : in.front()));
}

void RequirePresent(const std::string& dir, const std::string& needle, const char* what) {
  BOOST_REQUIRE_MESSAGE(!FilesWith(dir, needle).empty(), what << ": expected the bytes to be on disk");
}

bool IsNotFound(DB& db, const std::string& key) {
  std::string v;
  return db.Get(key, &v).Is(Code::kNotFound);
}

void CheckGet(DB& db, const std::string& key, const std::string& want) {
  std::string v;
  Status s = db.Get(key, &v);
  BOOST_REQUIRE_MESSAGE(s.ok(), "Get: " << s.ToString());
  BOOST_REQUIRE_MESSAGE(v == want, "Get returned the wrong value");
}

std::map<std::string, std::string> ScanAll(DB& db) {
  std::map<std::string, std::string> out;
  ScanOptions so;
  so.limit = kMaxScanLimit;
  for (;;) {
    ScanResult r;
    Must(db.Scan(so, &r), "Scan");
    for (KV& kv : r.items) out[kv.key] = std::move(kv.value);
    if (!r.has_next) break;
    so.start = r.next;
  }
  return out;
}

Options Small(SyncMode m = SyncMode::kAlways) {
  Options o;
  o.memtable_size = 2048;
  o.block_size = 256;
  o.max_table_bytes = 4096;
  o.tier_fanout = 3;
  o.sync_mode = m;
  o.sync_interval = std::chrono::milliseconds(5);
  return o;
}

// Filler writes n other keys with values of about 100 bytes.
void Fill(DB& db, Rng& r, int n, const std::string& prefix = "fill-") {
  for (int i = 0; i < n; i++) {
    Must(db.Put(prefix + r.Token(), "filler-" + r.Token() + std::string(80, 'f')), "Put filler");
  }
}

std::string BaseNameOfLogs(const PurgeReceipt& r, const std::string& ext) {
  for (const std::string& f : r.files_removed) {
    if (f.size() > ext.size() && f.compare(f.size() - ext.size(), ext.size(), ext) == 0) return f;
  }
  return "";
}

// Mode names every configuration the purge must work in.
struct Mode {
  const char* name;
  SyncMode sync;
  bool inline_bg;
};
const Mode kModes[] = {
    {"always", SyncMode::kAlways, false},   {"interval", SyncMode::kInterval, false},
    {"never", SyncMode::kNever, false},     {"always+inline", SyncMode::kAlways, true},
    {"never+inline", SyncMode::kNever, true},
};

Options ModeOptions(const Mode& m) {
  Options o = Small(m.sync);
  o.inline_background = m.inline_bg;
  return o;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(purge)

BOOST_AUTO_TEST_CASE(argument_errors) {
  testutil::TempDir dir;
  auto db = OpenDB(dir.path());
  PurgeReceipt r;
  BOOST_TEST(db->Purge({}, &r).Is(Code::kInvalidArgument));
  BOOST_TEST(db->Purge({""}, &r).Is(Code::kEmptyKey));
  BOOST_TEST(db->Purge({"a", std::string(kMaxKeySize + 1, 'k')}, &r).Is(Code::kKeyTooLarge));
  BOOST_TEST(db->GetStats().purges == 0u);
  Must(db->Close(), "Close");
  BOOST_TEST(db->Purge({"a"}, &r).Is(Code::kClosed));
}

BOOST_AUTO_TEST_CASE(missing_key_is_fine) {
  testutil::TempDir dir;
  auto db = OpenDB(dir.path(), Small());
  Rng rng(1);
  Fill(*db, rng, 50);
  auto before = ScanAll(*db);
  PurgeReceipt r;
  Must(db->Purge({"no-such-key"}, &r), "Purge");
  BOOST_TEST(r.keys == 1);
  BOOST_TEST(r.versions_removed == 1);  // the tombstone of the mark itself
  BOOST_TEST(r.rewritten.size() == 1u);
  BOOST_TEST(ScanAll(*db) == before);
  BOOST_TEST(db->GetStats().purges == 1u);
}

BOOST_AUTO_TEST_CASE(key_in_memtable_only) {
  testutil::TempDir dir;
  Options o;  // big memtable: nothing is flushed before the purge
  auto db = OpenDB(dir.path(), o);
  Rng rng(2);
  std::string k = NewKey(rng), v = NewValue(rng);
  Must(db->Put(k, v), "Put");
  Must(db->Put("other", "other-value"), "Put");
  RequirePresent(dir.path(), v, "before");
  PurgeReceipt r;
  Must(db->Purge({k}, &r), "Purge");
  BOOST_TEST(IsNotFound(*db, k));
  CheckGet(*db, "other", "other-value");
  RequireAbsent(dir.path(), k, "key");
  RequireAbsent(dir.path(), v, "value");
  BOOST_TEST(r.keys == 1);
  BOOST_TEST(r.versions_removed == 1);  // only the tombstone: the value never left the log
  BOOST_TEST(!BaseNameOfLogs(r, ".log").empty());
  Must(db->Close(), "Close");
  db = OpenDB(dir.path(), o);
  BOOST_TEST(IsNotFound(*db, k));
  CheckGet(*db, "other", "other-value");
  RequireAbsent(dir.path(), v, "after reopen");
}

BOOST_AUTO_TEST_CASE(key_in_older_memtables_and_tables) {
  for (const Mode& m : kModes) {
    BOOST_TEST_CONTEXT(m.name) {
      testutil::TempDir dir;
      auto db = OpenDB(dir.path(), ModeOptions(m));
      Rng rng(3);
      std::string k = NewKey(rng);
      std::vector<std::string> values;
      for (int round = 0; round < 6; round++) {
        values.push_back(NewValue(rng));
        Must(db->Put(k, values.back()), "Put");
        Fill(*db, rng, 12);
      }
      values.push_back(NewValue(rng));
      Must(db->Put(k, values.back()), "Put");  // may still be in the memtable
      auto before = ScanAll(*db);
      before.erase(k);
      PurgeReceipt r;
      Must(db->Purge({k}, &r), "Purge");
      BOOST_TEST(IsNotFound(*db, k));
      BOOST_TEST(ScanAll(*db) == before);
      RequireAbsent(dir.path(), k, "key");
      for (const std::string& v : values) RequireAbsent(dir.path(), v, "value");
      BOOST_TEST(r.tables_checked >= 1);
      BOOST_TEST(r.versions_removed >= 1);
      Must(db->Close(), "Close");
      db = OpenDB(dir.path(), ModeOptions(m));
      BOOST_TEST(IsNotFound(*db, k));
      BOOST_TEST(ScanAll(*db) == before);
    }
  }
}

BOOST_AUTO_TEST_CASE(key_in_several_tiers) {
  testutil::TempDir dir;
  Options o = Small();
  o.tier_fanout = 2;
  auto db = OpenDB(dir.path(), o);
  Rng rng(4);
  std::string k = NewKey(rng);
  std::vector<std::string> values;
  for (int round = 0; round < 40; round++) {
    values.push_back(NewValue(rng));
    Must(db->Put(k, values.back()), "Put");
    Fill(*db, rng, 14);
    if (db->GetStats().tables_per_tier.size() >= 3 && round > 12) break;
  }
  Must(db->Flush(), "Flush");
  BOOST_TEST_REQUIRE(db->GetStats().tables_per_tier.size() >= 2u);
  auto before = ScanAll(*db);
  before.erase(k);
  PurgeReceipt r;
  Must(db->Purge({k}, &r), "Purge");
  BOOST_TEST(IsNotFound(*db, k));
  BOOST_TEST(ScanAll(*db) == before);
  RequireAbsent(dir.path(), k, "key");
  for (const std::string& v : values) RequireAbsent(dir.path(), v, "value");
}

BOOST_AUTO_TEST_CASE(table_becomes_empty) {
  testutil::TempDir dir;
  Options o = Small();
  o.disable_auto_compaction = true;
  auto db = OpenDB(dir.path(), o);
  Rng rng(5);
  std::string k = NewKey(rng), v = NewValue(rng);
  Must(db->Put(k, v), "Put");
  Must(db->Flush(), "Flush");  // a table that holds only k
  Fill(*db, rng, 5);
  Must(db->Flush(), "Flush");
  int64_t tables = db->GetStats().tables;
  PurgeReceipt r;
  Must(db->Purge({k}, &r), "Purge");
  // The table of k vanishes, and so does the table of the mark (it held only the tombstone).
  BOOST_TEST(db->GetStats().tables == tables - 1);
  bool saw_empty = false;
  for (const PurgedTable& pt : r.rewritten) {
    if (pt.new_num == 0) {
      saw_empty = true;
      BOOST_TEST(pt.new_bytes == 0);
    }
  }
  BOOST_TEST(saw_empty);
  RequireAbsent(dir.path(), k, "key");
  RequireAbsent(dir.path(), v, "value");
  BOOST_TEST(IsNotFound(*db, k));
}

BOOST_AUTO_TEST_CASE(many_keys_one_call) {
  testutil::TempDir dir;
  auto db = OpenDB(dir.path(), Small());
  Rng rng(6);
  std::map<std::string, std::string> model;
  std::vector<std::string> doomed;
  std::vector<std::string> doomed_values;
  for (int i = 0; i < 200; i++) {
    std::string k = NewKey(rng), v = NewValue(rng);
    Must(db->Put(k, v), "Put");
    if (i % 3 == 0) {
      doomed.push_back(k);
      doomed_values.push_back(v);
    } else {
      model[k] = v;
    }
  }
  doomed.push_back(doomed.front());  // duplicates are fine
  doomed.push_back("not-there");
  PurgeReceipt r;
  Must(db->Purge(doomed, &r), "Purge");
  BOOST_TEST(r.keys == static_cast<int64_t>(doomed.size()) - 2 + 1);
  BOOST_TEST(ScanAll(*db) == model);
  for (const std::string& k : doomed) RequireAbsent(dir.path(), k, "key");
  for (const std::string& v : doomed_values) RequireAbsent(dir.path(), v, "value");
  for (const auto& [k, v] : model) BOOST_REQUIRE(!k.empty());
  // The survivors are still on disk, in the rewritten tables.
  RequirePresent(dir.path(), model.begin()->second, "survivor");
}

BOOST_AUTO_TEST_CASE(neighbours_and_other_versions_are_untouched) {
  testutil::TempDir dir;
  Options o = Small();
  o.disable_auto_compaction = true;
  auto db = OpenDB(dir.path(), o);
  Rng rng(7);
  std::string k = "mid-" + rng.Token();
  std::vector<std::string> neighbours = {k.substr(0, k.size() - 1), k + std::string(1, '\0'),
                                         k + "0", "mid", "mid-", "a", "zzz"};
  std::map<std::string, std::string> model;
  // Old versions of k and of its neighbours in older tables, the purge, then newer data.
  for (int round = 0; round < 4; round++) {
    Must(db->Put(k, NewValue(rng)), "Put");
    for (const std::string& n : neighbours) {
      model[n] = NewValue(rng);
      Must(db->Put(n, model[n]), "Put neighbour");
    }
    Must(db->Flush(), "Flush");
  }
  PurgeReceipt r;
  Must(db->Purge({k}, &r), "Purge");
  BOOST_TEST(IsNotFound(*db, k));
  BOOST_TEST(ScanAll(*db) == model);
  // Newer versions across tables win after the purge, as before.
  for (const std::string& n : neighbours) {
    model[n] = NewValue(rng);
    Must(db->Put(n, model[n]), "Put");
  }
  Must(db->Flush(), "Flush");
  BOOST_TEST(ScanAll(*db) == model);
  Must(db->Compact(), "Compact");
  BOOST_TEST(ScanAll(*db) == model);
}

BOOST_AUTO_TEST_CASE(put_after_purge_is_kept) {
  for (const Mode& m : kModes) {
    BOOST_TEST_CONTEXT(m.name) {
      testutil::TempDir dir;
      auto db = OpenDB(dir.path(), ModeOptions(m));
      Rng rng(8);
      std::string k = NewKey(rng), old = NewValue(rng), fresh = NewValue(rng);
      Must(db->Put(k, old), "Put");
      Fill(*db, rng, 10);
      Must(db->Purge({k}, nullptr), "Purge");
      BOOST_TEST(IsNotFound(*db, k));
      Must(db->Put(k, fresh), "Put again");
      CheckGet(*db, k, fresh);
      RequireAbsent(dir.path(), old, "old value");
      Must(db->Flush(), "Flush");
      Must(db->Compact(), "Compact");
      CheckGet(*db, k, fresh);
      Must(db->Close(), "Close");
      db = OpenDB(dir.path(), ModeOptions(m));
      CheckGet(*db, k, fresh);
      RequireAbsent(dir.path(), old, "old value after reopen");
      // And a second purge removes the new value as well.
      Must(db->Purge({k}, nullptr), "Purge 2");
      BOOST_TEST(IsNotFound(*db, k));
      RequireAbsent(dir.path(), fresh, "new value");
    }
  }
}

// Builds a data directory whose WAL says: Put(k, old), mark(k), Put(k, fresh), on top of a
// table that holds an older version of k. This is what a crash after a Put that followed
// a purge looks like.
BOOST_AUTO_TEST_CASE(put_after_mark_in_the_same_log) {
  testutil::TempDir dir;
  Rng rng(9);
  std::string k = NewKey(rng), in_table = NewValue(rng), in_log = NewValue(rng),
              fresh = NewValue(rng);
  {
    Options o = Small();
    o.disable_auto_compaction = true;
    auto db = OpenDB(dir.path(), o);
    Must(db->Put(k, in_table), "Put");
    Must(db->Flush(), "Flush");
    Must(db->Put("neighbour", "n1"), "Put");
    Must(db->Close(), "Close");
  }
  {
    std::unique_ptr<WalWriter> w;
    Must(WalWriter::Create(dir.path(), 900, &w), "wal");
    size_t n;
    auto add = [&](uint8_t kind, const std::string& key, const std::string& value) {
      std::string p;
      AppendEntry(&p, kind, key, value);
      Must(w->AddRecord(p, &n), "AddRecord");
    };
    add(kKindPut, k, in_log);
    add(kKindPurge, k, "");
    add(kKindPut, k, fresh);
    Must(w->Flush(), "flush");
    Must(w->Sync(), "sync");
    Must(w->Close(), "close");
  }
  auto db = OpenDB(dir.path(), Small());
  CheckGet(*db, k, fresh);
  CheckGet(*db, "neighbour", "n1");
  RequireAbsent(dir.path(), in_table, "table value");
  RequireAbsent(dir.path(), in_log, "log value");
  RequirePresent(dir.path(), fresh, "newer value");
  BOOST_TEST(DBTestPeer::Pending(*db).empty());
  BOOST_TEST(testutil::ReadFile(dir.Sub("MANIFEST")).find("purges") == std::string::npos);
  Must(db->Close(), "Close");
  db = OpenDB(dir.path(), Small());
  CheckGet(*db, k, fresh);
}

BOOST_AUTO_TEST_CASE(marks_in_the_log_finish_at_open) {
  testutil::TempDir dir;
  Rng rng(10);
  std::string k = NewKey(rng), v = NewValue(rng);
  {
    Options o = Small();
    o.disable_auto_compaction = true;
    auto db = OpenDB(dir.path(), o);
    Must(db->Put(k, v), "Put");
    Must(db->Flush(), "Flush");
    Must(db->Put("keep", "me"), "Put");
    Must(DBTestPeer::Mark(*db, {k}), "Mark");  // the mark is in the WAL, nothing else
    Must(db->Close(), "Close");
  }
  RequirePresent(dir.path(), v, "before open");
  auto db = OpenDB(dir.path(), Small());
  BOOST_TEST(IsNotFound(*db, k));
  CheckGet(*db, "keep", "me");
  RequireAbsent(dir.path(), v, "value");
  RequireAbsent(dir.path(), k, "key");
  BOOST_TEST(DBTestPeer::Pending(*db).empty());
}

BOOST_AUTO_TEST_CASE(pending_purge_in_the_manifest_finishes_at_open) {
  testutil::TempDir dir;
  Rng rng(11);
  std::string k = NewKey(rng), v = NewValue(rng);
  uint64_t seq = 0;
  {
    Options o = Small();
    o.disable_auto_compaction = true;
    auto db = OpenDB(dir.path(), o);
    Must(db->Put(k, v), "Put");
    Must(db->Flush(), "Flush");
    Must(db->Put("keep", "me"), "Put");
    Must(db->Flush(), "Flush");  // stands in for the table the mark was flushed into
    Must(db->Close(), "Close");
  }
  Manifest mf;
  bool found;
  Must(ReadManifest(dir.path(), &mf, &found), "ReadManifest");
  for (const ManifestTable& t : mf.tables) seq = std::max(seq, t.seq);
  mf.purges.push_back({k, seq});
  Must(WriteManifest(dir.path(), mf), "WriteManifest");
  BOOST_TEST(testutil::ReadFile(dir.Sub("MANIFEST")).find("\"purges\":[{\"key\":\"") !=
             std::string::npos);
  auto db = OpenDB(dir.path(), Small());
  BOOST_TEST(IsNotFound(*db, k));
  CheckGet(*db, "keep", "me");
  RequireAbsent(dir.path(), v, "value");
  RequireAbsent(dir.path(), k, "key");
  BOOST_TEST(DBTestPeer::Pending(*db).empty());
  BOOST_TEST(testutil::ReadFile(dir.Sub("MANIFEST")).find("purges") == std::string::npos);
}

BOOST_AUTO_TEST_CASE(bad_purges_in_the_manifest_are_corrupt) {
  const char* bad[] = {
      R"("purges":5)",
      R"("purges":[5])",
      R"("purges":[{"seq":3}])",
      R"("purges":[{"key":"abc","seq":3}])",
      R"("purges":[{"key":"AB","seq":3}])",
      R"("purges":[{"key":"zz","seq":3}])",
      R"("purges":[{"key":"","seq":3}])",
      R"("purges":[{"key":"ab"}])",
      R"("purges":[{"key":"ab","seq":"x"}])",
      R"("purges":[{"key":7,"seq":3}])",
  };
  for (const char* b : bad) {
    BOOST_TEST_CONTEXT(b) {
      testutil::TempDir dir;
      testutil::WriteFile(dir.Sub("MANIFEST"),
                          std::string(R"({"version":1,"next_file_num":3,"tables":[],)") + b + "}");
      std::unique_ptr<DB> db;
      BOOST_TEST(DB::Open(dir.path(), {}, &db).Is(Code::kCorrupt));
    }
  }
}

BOOST_AUTO_TEST_CASE(manifest_purges_round_trip) {
  testutil::TempDir dir;
  Manifest m;
  m.next_file_num = 9;
  m.tables = {{8, 8, 0}};
  m.purges = {{std::string("\x00\xff", 2), 8}, {"k", 7}};
  BOOST_TEST(EncodeManifest(m) ==
             R"({"version":1,"next_file_num":9,"tables":[{"num":8,"seq":8,"tier":0}],)"
             R"("purges":[{"key":"00ff","seq":8},{"key":"6b","seq":7}]})");
  BOOST_REQUIRE(WriteManifest(dir.path(), m).ok());
  Manifest out;
  bool found;
  BOOST_REQUIRE(ReadManifest(dir.path(), &out, &found).ok());
  BOOST_TEST((out.purges == m.purges));
  // Without purges the bytes are what older versions wrote.
  m.purges.clear();
  BOOST_TEST(EncodeManifest(m) ==
             R"({"version":1,"next_file_num":9,"tables":[{"num":8,"seq":8,"tier":0}]})");
  // The same key twice keeps the highest seq.
  testutil::WriteFile(dir.Sub("MANIFEST"),
                      R"({"version":1,"next_file_num":9,"tables":[],"purges":[)"
                      R"({"key":"6b","seq":3},{"key":"6b","seq":5},{"key":"6b","seq":4}]})");
  BOOST_REQUIRE(ReadManifest(dir.path(), &out, &found).ok());
  BOOST_TEST_REQUIRE(out.purges.size() == 1u);
  BOOST_TEST(out.purges[0].seq == 5u);
}

BOOST_AUTO_TEST_CASE(a_mark_in_a_table_is_corruption) {
  // TableWriter refuses marks, and a table that has one anyway (a hand-made file with a
  // valid checksum) is reported as corrupt by Get and by iterators.
  testutil::TempDir dir;
  std::string path = dir.Sub("000007.sst");
  std::unique_ptr<TableWriter> w;
  Must(TableWriter::Create(path, 256, 10, &w), "Create");
  BOOST_TEST(!w->Add(kKindPurge, "a", "").ok());
  Must(w->Add(kKindPut, "a", ""), "Add");
  int64_t size;
  Must(w->Finish(&size), "Finish");
  std::string data = testutil::ReadFile(path);
  // The only data block is the entry 01 01 00 'a', followed by its CRC.
  BOOST_REQUIRE(data.substr(0, 4) == std::string("\x01\x01\x00", 3) + "a");
  data[0] = static_cast<char>(kKindPurge);
  char crc[4];
  PutFixed32(crc, Crc32c(data.data(), 4));
  data.replace(4, 4, crc, 4);
  testutil::WriteFile(path, data);
  std::shared_ptr<Table> t;
  Must(Table::Open(path, 7, &t), "Open");
  bool found;
  uint8_t kind;
  std::string v;
  BOOST_TEST(t->Get("a", BloomHash("a"), false, nullptr, &found, &kind, &v).Is(Code::kCorrupt));
  auto it = t->NewIterator({});
  BOOST_TEST(!it->Valid());
  BOOST_TEST(it->status().Is(Code::kCorrupt));
}

BOOST_AUTO_TEST_CASE(decode_rules_for_marks) {
  std::string p;
  AppendEntry(&p, kKindPurge, "key", "ignored");
  BOOST_TEST(p == std::string("\x02\x03\x00key", 6));
  BOOST_TEST(ValidBatchPayload(p));
  DecodedEntry e;
  const char* q = p.data();
  BOOST_REQUIRE(DecodeEntry(&q, p.data() + p.size(), &e));
  BOOST_TEST(e.kind == kKindPurge);
  BOOST_TEST(e.key == "key");
  std::string bad = std::string("\x02\x03\x01key", 6) + "v";
  BOOST_TEST(!ValidBatchPayload(bad));
  BOOST_TEST(!ValidBatchPayload(std::string("\x03\x01\x00k", 4)));
}

BOOST_AUTO_TEST_CASE(memtable_turns_marks_into_tombstones) {
  MemTable m;
  std::string p;
  AppendEntry(&p, kKindPut, "a", "1");
  AppendEntry(&p, kKindPurge, "a", "");
  AppendEntry(&p, kKindPurge, "b", "");
  AppendEntry(&p, kKindPut, "c", "3");
  BOOST_REQUIRE(m.Apply(p).ok());
  std::string v;
  uint8_t kind;
  BOOST_REQUIRE(m.Get("a", &v, &kind));
  BOOST_TEST(kind == kKindDelete);
  BOOST_REQUIRE(m.Get("b", &v, &kind));
  BOOST_TEST(kind == kKindDelete);
  // A later Put does not make the memtable forget the mark.
  std::string q;
  AppendEntry(&q, kKindPut, "a", "2");
  BOOST_REQUIRE(m.Apply(q).ok());
  BOOST_REQUIRE(m.Get("a", &v, &kind));
  BOOST_TEST(kind == kKindPut);
  BOOST_TEST((m.PurgeKeys() == std::set<std::string>{"a", "b"}));
  BOOST_TEST(m.Count() == 3);
}

BOOST_AUTO_TEST_CASE(compaction_moves_the_pending_seq) {
  testutil::TempDir dir;
  Options o = Small();
  o.disable_auto_compaction = true;
  auto db = OpenDB(dir.path(), o);
  Rng rng(13);
  std::string k = NewKey(rng), v = NewValue(rng);
  Must(db->Put(k, v), "Put");
  Must(db->Put("keep", "me"), "Put");
  Must(db->Flush(), "Flush");
  // Mark and flush: the purge is pending, in the MANIFEST, and nothing has rewritten yet.
  Must(DBTestPeer::Mark(*db, {k}), "Mark");
  Must(db->Flush(), "Flush");
  auto pending = DBTestPeer::Pending(*db);
  BOOST_TEST_REQUIRE(pending.size() == 1u);
  uint64_t seq_before = pending[0].seq;
  Fill(*db, rng, 3);
  Must(db->Flush(), "Flush");
  Must(db->Compact(), "Compact");  // merges the mark's table with everything else
  pending = DBTestPeer::Pending(*db);
  BOOST_TEST_REQUIRE(pending.size() == 1u);
  BOOST_TEST(pending[0].seq > seq_before);
  BOOST_TEST(IsNotFound(*db, k));
  // The compaction already dropped the value, and the purge still completes cleanly.
  PurgeReceipt r;
  Must(db->Purge({"other"}, &r), "Purge");
  BOOST_TEST(DBTestPeer::Pending(*db).empty());
  RequireAbsent(dir.path(), v, "value");
  CheckGet(*db, "keep", "me");
}

BOOST_AUTO_TEST_CASE(manual_mark_then_purge_completes_both) {
  // A mark flushed earlier (as after a failed Purge) is carried out by the next Purge.
  testutil::TempDir dir;
  Options o = Small();
  o.disable_auto_compaction = true;
  auto db = OpenDB(dir.path(), o);
  Rng rng(14);
  std::string k1 = NewKey(rng), v1 = NewValue(rng), k2 = NewKey(rng), v2 = NewValue(rng);
  Must(db->Put(k1, v1), "Put");
  Must(db->Put(k2, v2), "Put");
  Must(db->Flush(), "Flush");
  Must(DBTestPeer::Mark(*db, {k1}), "Mark");
  Must(db->Flush(), "Flush");
  BOOST_TEST(DBTestPeer::Pending(*db).size() == 1u);
  PurgeReceipt r;
  Must(db->Purge({k2}, &r), "Purge");
  BOOST_TEST(DBTestPeer::Pending(*db).empty());
  for (const std::string& s : {k1, v1, k2, v2}) RequireAbsent(dir.path(), s, "purged bytes");
}

// A reader that still holds a table keeps its file (and the key) alive. Purge must not
// return before the reader lets go, and must return right after.
BOOST_AUTO_TEST_CASE(pinned_reader_delays_completion) {
  for (const Mode& m : kModes) {
    BOOST_TEST_CONTEXT(m.name) {
      testutil::TempDir dir;
      Options o = ModeOptions(m);
      o.disable_auto_compaction = true;
      auto db = OpenDB(dir.path(), o);
      Rng rng(15);
      std::string k = NewKey(rng), v = NewValue(rng);
      Must(db->Put(k, v), "Put");
      Fill(*db, rng, 5);
      Must(db->Flush(), "Flush");
      auto pin = DBTestPeer::Pin(*db);
      std::atomic<bool> done{false};
      auto fut = std::async(std::launch::async, [&] {
        Status s = db->Purge({k}, nullptr);
        done.store(true);
        return s;
      });
      // The rewrite installs the new tables quickly; the reads already see the purge.
      BOOST_REQUIRE(testutil::WaitFor([&] { return IsNotFound(*db, k); }));
      BOOST_REQUIRE(fut.wait_for(std::chrono::milliseconds(300)) == std::future_status::timeout);
      BOOST_TEST(!done.load());
      RequirePresent(dir.path(), v, "old file is still open, so still there");
      pin.reset();
      Must(fut.get(), "Purge");
      RequireAbsent(dir.path(), v, "value");
      RequireAbsent(dir.path(), k, "key");
    }
  }
}

BOOST_AUTO_TEST_CASE(close_while_waiting_for_a_reader_returns_closed) {
  testutil::TempDir dir;
  Options o = Small();
  o.disable_auto_compaction = true;
  auto db = OpenDB(dir.path(), o);
  Rng rng(16);
  std::string k = NewKey(rng), v = NewValue(rng);
  Must(db->Put(k, v), "Put");
  Must(db->Flush(), "Flush");
  auto pin = DBTestPeer::Pin(*db);
  auto fut = std::async(std::launch::async, [&] { return db->Purge({k}, nullptr); });
  BOOST_REQUIRE(testutil::WaitFor([&] { return IsNotFound(*db, k); }));
  BOOST_REQUIRE(fut.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout);
  Must(db->Close(), "Close");
  BOOST_TEST(fut.get().Is(Code::kClosed));
  pin.reset();
  db.reset();
  // The purge was finished in the MANIFEST; the old file went when the reader let go.
  RequireAbsent(dir.path(), v, "value");
}

BOOST_AUTO_TEST_CASE(scanning_readers_do_not_break_purge) {
  testutil::TempDir dir;
  auto db = OpenDB(dir.path(), Small());
  Rng rng(17);
  std::map<std::string, std::string> model;
  for (int i = 0; i < 150; i++) {
    std::string k = Fmt("scan-%04d", i);
    model[k] = NewValue(rng);
    Must(db->Put(k, model[k]), "Put");
  }
  std::atomic<bool> stop{false};
  std::atomic<int> bad{0};
  std::vector<std::thread> readers;
  for (int i = 0; i < 3; i++) {
    readers.emplace_back([&, i] {
      while (!stop.load()) {
        ScanResult r;
        ScanOptions so;
        so.limit = 1000;
        if (!db->Scan(so, &r).ok()) bad++;
        std::string v;
        Status s = db->Get(Fmt("scan-%04d", (i * 37) % 150), &v);
        if (!s.ok() && !s.Is(Code::kNotFound)) bad++;
      }
    });
  }
  std::vector<std::string> gone;
  for (int round = 0; round < 10; round++) {
    std::vector<std::string> ks;
    for (int j = 0; j < 5; j++) {
      std::string k = Fmt("scan-%04d", round * 5 + j);
      ks.push_back(k);
      gone.push_back(model[k]);
      model.erase(k);
    }
    Must(db->Purge(ks, nullptr), "Purge");
    for (const std::string& v : gone) RequireAbsent(dir.path(), v, "value");
  }
  stop.store(true);
  for (auto& t : readers) t.join();
  BOOST_TEST(bad.load() == 0);
  BOOST_TEST(ScanAll(*db) == model);
}

BOOST_AUTO_TEST_CASE(bloom_off_and_toggled) {
  for (int bits : {-1, 0}) {
    for (bool runtime_off : {false, true}) {
      BOOST_TEST_CONTEXT("bits=" << bits << " runtime_off=" << runtime_off) {
        testutil::TempDir dir;
        Options o = Small();
        o.bloom_bits_per_key = bits;
        auto db = OpenDB(dir.path(), o);
        db->SetBloomEnabled(!runtime_off);
        Rng rng(18);
        std::string k = NewKey(rng), v = NewValue(rng);
        Must(db->Put(k, v), "Put");
        Fill(*db, rng, 40);
        PurgeReceipt r;
        Must(db->Purge({k}, &r), "Purge");
        BOOST_TEST(IsNotFound(*db, k));
        RequireAbsent(dir.path(), v, "value");
        RequireAbsent(dir.path(), k, "key");
        db->SetBloomEnabled(runtime_off);
        Must(db->Put(k, v), "Put");
        Must(db->Flush(), "Flush");
        Must(db->Purge({k}, &r), "Purge");
        RequireAbsent(dir.path(), v, "value");
      }
    }
  }
}

BOOST_AUTO_TEST_CASE(without_auto_compaction) {
  testutil::TempDir dir;
  Options o = Small();
  o.disable_auto_compaction = true;
  auto db = OpenDB(dir.path(), o);
  Rng rng(19);
  std::string k = NewKey(rng);
  std::vector<std::string> values;
  for (int i = 0; i < 8; i++) {
    values.push_back(NewValue(rng));
    Must(db->Put(k, values.back()), "Put");
    Fill(*db, rng, 8);
    Must(db->Flush(), "Flush");
  }
  BOOST_TEST(db->GetStats().tables >= 8);
  PurgeReceipt r;
  Must(db->Purge({k}, &r), "Purge");
  BOOST_TEST(r.versions_removed == 9);  // eight values and the tombstone
  BOOST_TEST(r.tables_checked >= 8);
  for (const std::string& v : values) RequireAbsent(dir.path(), v, "value");
}

BOOST_AUTO_TEST_CASE(receipt_matches_reality) {
  testutil::TempDir dir;
  Options o = Small();
  o.disable_auto_compaction = true;
  auto db = OpenDB(dir.path(), o);
  Rng rng(20);
  std::string k = NewKey(rng);
  for (int i = 0; i < 3; i++) {
    Must(db->Put(k, NewValue(rng)), "Put");
    Fill(*db, rng, 10);
    Must(db->Flush(), "Flush");
  }
  for (int i = 0; i < 4; i++) {  // tables that have nothing to do with k
    Fill(*db, rng, 10, "zzz-");
    Must(db->Flush(), "Flush");
  }
  Stats before = db->GetStats();
  std::set<std::string> files_before;
  for (const auto& [name, data] : RawFiles(dir.path())) files_before.insert(name);
  PurgeReceipt r;
  Must(db->Purge({k}, &r), "Purge");
  Stats after = db->GetStats();
  std::set<std::string> files_after;
  for (const auto& [name, data] : RawFiles(dir.path())) files_after.insert(name);

  BOOST_TEST(r.keys == 1);
  BOOST_TEST(r.versions_removed == 4);  // three values and the tombstone
  BOOST_TEST(r.rewritten.size() == 4u);
  int64_t old_bytes = 0, new_bytes = 0;
  for (const PurgedTable& pt : r.rewritten) {
    old_bytes += pt.old_bytes;
    new_bytes += pt.new_bytes;
    BOOST_TEST(pt.tier == 0);
    if (pt.new_num != 0) {
      BOOST_TEST(std::filesystem::file_size(Fmt("%s/%06llu.sst", dir.path().c_str(),
                                                static_cast<unsigned long long>(pt.new_num))) ==
                 static_cast<uintmax_t>(pt.new_bytes));
    }
    BOOST_TEST(!std::filesystem::exists(Fmt("%s/%06llu.sst", dir.path().c_str(),
                                            static_cast<unsigned long long>(pt.old_num))));
  }
  BOOST_TEST(r.bytes_read == old_bytes);
  BOOST_TEST(r.bytes_written == new_bytes);
  BOOST_TEST(r.live_bytes > before.table_bytes);  // plus the table the mark was flushed into
  BOOST_TEST(after.table_bytes == r.live_bytes - r.bytes_read + r.bytes_written);
  BOOST_TEST(r.tables_checked == 8);   // seven tables and the one the mark went into
  BOOST_TEST(r.tables_ruled_out == 4);  // the "zzz-" tables
  BOOST_TEST(r.elapsed.count() > 0);
  // Every name in files_removed existed before and is gone now.
  for (const std::string& f : r.files_removed) {
    BOOST_TEST(!files_after.count(f));
  }
  size_t gone = 0;
  for (const std::string& f : files_before) gone += files_after.count(f) ? 0 : 1;
  BOOST_TEST(gone > 0u);
  BOOST_TEST(r.files_removed.size() >= 5u);  // four tables and at least one log
}

BOOST_AUTO_TEST_CASE(tables_ruled_out_counts_untouched_tables) {
  testutil::TempDir dir;
  Options o = Small();
  o.disable_auto_compaction = true;
  auto db = OpenDB(dir.path(), o);
  Rng rng(21);
  std::string k = "m-" + rng.Token();
  Must(db->Put(k, NewValue(rng)), "Put");
  Must(db->Flush(), "Flush");
  // Older tables whose range lies far away from k.
  for (int i = 0; i < 3; i++) {
    Fill(*db, rng, 5, "a-");
    Must(db->Flush(), "Flush");
  }
  PurgeReceipt r;
  Must(db->Purge({k}, &r), "Purge");
  // Every table is older than the mark's, so all five are checked.
  BOOST_TEST(r.tables_checked == 5);
  BOOST_TEST(r.tables_ruled_out == 3);  // the three "a-" tables
}

BOOST_AUTO_TEST_CASE(no_key_in_logs_or_errors) {
  testutil::TempDir dir;
  std::mutex mu;
  std::vector<std::string> lines;
  Options o = Small();
  o.logger = [&](const std::string& s) {
    std::lock_guard l(mu);
    lines.push_back(s);
  };
  Rng rng(22);
  std::string k = NewKey(rng), v = NewValue(rng);
  {
    auto db = OpenDB(dir.path(), o);
    Must(db->Put(k, v), "Put");
    Fill(*db, rng, 30);
    PurgeReceipt r;
    Must(db->Purge({k}, &r), "Purge");
    for (const std::string& f : r.files_removed) BOOST_TEST(f.find(k) == std::string::npos);
    Must(DBTestPeer::Mark(*db, {k}), "Mark");  // leave one for recovery to log about
    Must(db->Close(), "Close");
    Status s = db->Purge({k}, &r);
    BOOST_TEST(s.ToString().find(k) == std::string::npos);
  }
  auto db = OpenDB(dir.path(), o);
  Must(db->Close(), "Close");
  std::lock_guard l(mu);
  BOOST_TEST(!lines.empty());
  bool saw_purge_line = false;
  for (const std::string& line : lines) {
    BOOST_TEST(line.find(k) == std::string::npos);
    BOOST_TEST(line.find(v) == std::string::npos);
    if (line.find("purged") != std::string::npos) saw_purge_line = true;
  }
  BOOST_TEST(saw_purge_line);
}

BOOST_AUTO_TEST_CASE(failed_rewrite_leaves_the_purge_pending) {
  // A directory named MANIFEST.tmp makes every MANIFEST write fail. The purge must stay
  // pending, and the next attempt (or the next Open) finishes it.
  testutil::TempDir dir;
  Options o = Small();
  o.disable_auto_compaction = true;
  auto db = OpenDB(dir.path(), o);
  Rng rng(23);
  std::string k = NewKey(rng), v = NewValue(rng);
  Must(db->Put(k, v), "Put");
  Must(db->Flush(), "Flush");
  Must(DBTestPeer::Mark(*db, {k}), "Mark");
  Must(db->Flush(), "Flush");
  BOOST_TEST_REQUIRE(DBTestPeer::Pending(*db).size() == 1u);
  std::filesystem::create_directory(dir.Sub("MANIFEST.tmp"));
  BOOST_TEST(!DBTestPeer::Rewrite(*db).ok());
  BOOST_TEST(DBTestPeer::Pending(*db).size() == 1u);
  BOOST_TEST(IsNotFound(*db, k));
  std::filesystem::remove(dir.Sub("MANIFEST.tmp"));
  RequirePresent(dir.path(), v, "still there");
  Must(DBTestPeer::Rewrite(*db), "Rewrite");
  BOOST_TEST(DBTestPeer::Pending(*db).empty());
  RequireAbsent(dir.path(), v, "value");

  // The same failure, then a restart instead of a retry.
  std::string k2 = NewKey(rng), v2 = NewValue(rng);
  Must(db->Put(k2, v2), "Put");
  Must(db->Flush(), "Flush");
  Must(DBTestPeer::Mark(*db, {k2}), "Mark");
  Must(db->Flush(), "Flush");
  std::filesystem::create_directory(dir.Sub("MANIFEST.tmp"));
  BOOST_TEST(!DBTestPeer::Rewrite(*db).ok());
  std::filesystem::remove(dir.Sub("MANIFEST.tmp"));
  db.reset();
  db = OpenDB(dir.path(), o);
  BOOST_TEST(IsNotFound(*db, k2));
  RequireAbsent(dir.path(), v2, "value");
  RequireAbsent(dir.path(), k2, "key");
  BOOST_TEST(DBTestPeer::Pending(*db).empty());
}

BOOST_AUTO_TEST_CASE(directory_with_a_trailing_slash) {
  testutil::TempDir tmp;
  std::string dir = tmp.path() + "/";
  Options o = Small();
  o.disable_auto_compaction = true;
  auto db = OpenDB(dir, o);
  Rng rng(24);
  std::string k = NewKey(rng), v = NewValue(rng);
  for (int i = 0; i < 3; i++) {
    Must(db->Put(k, i == 0 ? v : NewValue(rng)), "Put");
    Fill(*db, rng, 8);
    Must(db->Flush(), "Flush");
  }
  Must(db->Put(k, NewValue(rng)), "Put");
  PurgeReceipt r;
  Must(db->Purge({k}, &r), "Purge");
  BOOST_TEST_REQUIRE(r.rewritten.size() >= 3u);
  std::set<std::string> names(r.files_removed.begin(), r.files_removed.end());
  BOOST_TEST(names.size() == r.files_removed.size());
  for (const PurgedTable& pt : r.rewritten) {
    std::string old_name = Fmt("%06llu.sst", static_cast<unsigned long long>(pt.old_num));
    BOOST_TEST(names.count(old_name) == 1u);
    BOOST_TEST(!std::filesystem::exists(tmp.Sub(old_name)));
    if (pt.new_num != 0) {
      BOOST_TEST(std::filesystem::exists(
          tmp.Sub(Fmt("%06llu.sst", static_cast<unsigned long long>(pt.new_num)))));
    }
  }
  bool saw_log = false;
  for (const std::string& n : r.files_removed) {
    BOOST_TEST((n.size() >= 10 && n[0] >= '0' && n[0] <= '9'));  // no letter was cut off
    BOOST_TEST(!std::filesystem::exists(tmp.Sub(n)));
    saw_log = saw_log || n.substr(n.size() - 4) == ".log";
  }
  BOOST_TEST(saw_log);
  RequireAbsent(tmp.path(), v, "value");
}

// A compaction does not notice when deleting an old table fails, so the purge has to find the
// file by itself.
BOOST_AUTO_TEST_CASE(removes_a_table_that_was_left_behind) {
  testutil::TempDir dir, aside;
  Options o = Small();
  o.disable_auto_compaction = true;
  auto db = OpenDB(dir.path(), o);
  Rng rng(26);
  std::string k = NewKey(rng), v = NewValue(rng);
  Must(db->Put(k, v), "Put");
  Must(db->Flush(), "Flush");
  auto tables = testutil::Glob(dir.path(), ".sst");
  BOOST_TEST_REQUIRE(tables.size() == 1u);
  std::string name = std::filesystem::path(tables[0]).filename().string();
  std::filesystem::copy_file(tables[0], aside.Sub(name));
  Must(db->Put(k, NewValue(rng)), "Put");
  Must(db->Compact(), "Compact");
  BOOST_TEST_REQUIRE(!std::filesystem::exists(dir.Sub(name)));
  std::filesystem::copy_file(aside.Sub(name), dir.Sub(name));
  RequirePresent(dir.path(), v, "left behind");

  PurgeReceipt r;
  Must(db->Purge({k}, &r), "Purge");
  RequireAbsent(dir.path(), v, "value");
  RequireAbsent(dir.path(), k, "key");
  BOOST_TEST(std::count(r.files_removed.begin(), r.files_removed.end(), name) == 1);
}

BOOST_AUTO_TEST_CASE(no_receipt_while_an_old_table_cannot_be_deleted) {
  // The database keeps reading the table through its open file, while its name now belongs to
  // a directory, which unlink refuses to remove.
  testutil::TempDir dir, aside;
  Options o = Small();
  o.disable_auto_compaction = true;
  auto db = OpenDB(dir.path(), o);
  Rng rng(27);
  std::string k = NewKey(rng), v = NewValue(rng);
  Must(db->Put(k, v), "Put");
  Fill(*db, rng, 5);
  Must(db->Flush(), "Flush");
  auto tables = testutil::Glob(dir.path(), ".sst");
  BOOST_TEST_REQUIRE(tables.size() == 1u);
  std::string name = std::filesystem::path(tables[0]).filename().string();
  std::filesystem::rename(tables[0], aside.Sub(name));
  std::filesystem::create_directory(dir.Sub(name));

  for (int i = 0; i < 3; i++) {
    PurgeReceipt r;
    r.keys = -1;
    Status s = db->Purge({k}, &r);
    BOOST_TEST(!s.ok(), "attempt " << i << " returned OK");
    BOOST_TEST(r.keys == -1);
    BOOST_TEST(s.ToString().find(k) == std::string::npos);
    BOOST_TEST(IsNotFound(*db, k));
  }
  // Now the delete can work, and so does the retry, without reopening.
  std::filesystem::remove(dir.Sub(name));
  std::filesystem::rename(aside.Sub(name), dir.Sub(name));
  RequirePresent(dir.path(), v, "still there");
  Must(db->Purge({k}, nullptr), "Purge");
  RequireAbsent(dir.path(), v, "value");
  RequireAbsent(dir.path(), k, "key");
}

#ifdef __APPLE__
BOOST_AUTO_TEST_CASE(open_fails_while_an_old_table_cannot_be_deleted) {
  // An immutable file can be read but not deleted.
  testutil::TempDir dir;
  Options o = Small();
  o.disable_auto_compaction = true;
  auto db = OpenDB(dir.path(), o);
  Rng rng(28);
  std::string k = NewKey(rng), v = NewValue(rng);
  Must(db->Put(k, v), "Put");
  Must(db->Flush(), "Flush");
  auto tables = testutil::Glob(dir.path(), ".sst");
  BOOST_TEST_REQUIRE(tables.size() == 1u);
  Must(DBTestPeer::Mark(*db, {k}), "Mark");
  db.reset();

  BOOST_TEST_REQUIRE(::chflags(tables[0].c_str(), UF_IMMUTABLE) == 0);
  for (int i = 0; i < 2; i++) {
    std::unique_ptr<DB> again;
    BOOST_TEST(!DB::Open(dir.path(), o, &again).ok(), "attempt " << i << " returned OK");
  }
  RequirePresent(dir.path(), v, "still there");
  BOOST_TEST_REQUIRE(::chflags(tables[0].c_str(), 0) == 0);
  db = OpenDB(dir.path(), o);
  BOOST_TEST(IsNotFound(*db, k));
  RequireAbsent(dir.path(), v, "value");
  RequireAbsent(dir.path(), k, "key");
}
#endif

// CheckPurged is what makes the receipt trustworthy, so it has to be able to fail.
BOOST_AUTO_TEST_CASE(check_catches_leftovers) {
  testutil::TempDir dir;
  Options o = Small();
  o.disable_auto_compaction = true;
  auto db = OpenDB(dir.path(), o);
  Rng rng(25);
  std::string k = NewKey(rng), v = NewValue(rng);
  Must(db->Put(k, v), "Put");
  Fill(*db, rng, 5);
  Must(db->Flush(), "Flush");
  Must(db->Put("later", "x"), "Put");
  Must(db->Flush(), "Flush");
  auto tables = testutil::Glob(dir.path(), ".sst");
  BOOST_TEST_REQUIRE(tables.size() == 2u);
  std::string old_name = std::filesystem::path(tables[0]).filename().string();

  DBTestPeer::Result clean;
  BOOST_TEST(DBTestPeer::Check(*db, clean, {}).ok());

  // A replaced table that still exists, and a log that still exists.
  DBTestPeer::Result r;
  r.old_files = {old_name};
  Status s = DBTestPeer::Check(*db, r, {});
  BOOST_TEST(s.Is(Code::kCorrupt));
  BOOST_TEST(s.ToString().find(k) == std::string::npos);
  s = DBTestPeer::Check(*db, clean, {old_name});
  BOOST_TEST(s.Is(Code::kCorrupt));
  BOOST_TEST(s.ToString().find(k) == std::string::npos);

  // A live table that still holds a purged key: the purge was never carried out.
  DBTestPeer::Result live;
  live.handled = {{k, ~uint64_t{0}}};
  s = DBTestPeer::Check(*db, live, {});
  BOOST_TEST(s.Is(Code::kCorrupt));
  BOOST_TEST(s.ToString().find(k) == std::string::npos);
  BOOST_TEST(s.ToString().find(Hex(k)) == std::string::npos);
  // Not for a key it does not hold, nor for a purge older than the table.
  live.handled = {{"absent", ~uint64_t{0}}, {k, 0}};
  BOOST_TEST(DBTestPeer::Check(*db, live, {}).ok());
}

// Several threads write, purge, compact and read at once. Each thread owns its keys, so
// the expected state is known.
BOOST_AUTO_TEST_CASE(purge_races_with_everything) {
  for (const Mode& m : {kModes[0], kModes[1], kModes[4]}) {
    BOOST_TEST_CONTEXT(m.name) {
      testutil::TempDir dir;
      Options o = ModeOptions(m);
      auto db = OpenDB(dir.path(), o);
      constexpr int kThreads = 3;
      std::vector<std::map<std::string, std::string>> models(kThreads);
      std::vector<std::vector<std::string>> purged_values(kThreads);
      std::atomic<int> failures{0};
      std::vector<std::thread> ts;
      for (int t = 0; t < kThreads; t++) {
        ts.emplace_back([&, t] {
          Rng rng(100 + t);
          auto& model = models[t];
          for (int round = 0; round < 6; round++) {
            std::vector<std::string> doomed;
            for (int i = 0; i < 6; i++) {
              std::string k = Fmt("t%d-", t) + NewKey(rng);
              std::string v = NewValue(rng);
              if (!db->Put(k, v).ok()) failures++;
              if (i % 2 == 0) {
                doomed.push_back(k);
                purged_values[t].push_back(v);
              } else {
                model[k] = v;
              }
            }
            for (int i = 0; i < 20; i++) {
              if (!db->Put(Fmt("t%d-fill-%04llu", t, static_cast<unsigned long long>(rng.Below(300))),
                           "f" + rng.Token())
                       .ok()) {
                failures++;
              }
            }
            if (t == 0 && round % 3 == 2 && !db->Compact().ok()) failures++;
            if (!db->Purge(doomed, nullptr).ok()) failures++;
            for (const std::string& k : doomed) {
              if (!IsNotFound(*db, k)) failures++;
            }
          }
        });
      }
      for (auto& t : ts) t.join();
      BOOST_TEST(failures.load() == 0);
      auto all = ScanAll(*db);
      for (int t = 0; t < kThreads; t++) {
        for (const auto& [k, v] : models[t]) {
          BOOST_TEST_REQUIRE((all.count(k) && all[k] == v));
        }
        for (const std::string& v : purged_values[t]) RequireAbsent(dir.path(), v, "value");
      }
      Must(db->Close(), "Close");
      db = OpenDB(dir.path(), o);
      auto again = ScanAll(*db);
      for (int t = 0; t < kThreads; t++) {
        for (const auto& [k, v] : models[t]) BOOST_TEST_REQUIRE((again.count(k) && again[k] == v));
      }
    }
  }
}

BOOST_AUTO_TEST_CASE(purge_racing_with_close) {
  for (int iter = 0; iter < 12; iter++) {
    BOOST_TEST_CONTEXT("iteration " << iter) {
      testutil::TempDir dir;
      Options o = Small();
      auto db = OpenDB(dir.path(), o);
      Rng rng(200 + iter);
      std::string k = NewKey(rng), v = NewValue(rng);
      Must(db->Put(k, v), "Put");
      Fill(*db, rng, 20);
      std::vector<std::future<Status>> fs;
      for (int i = 0; i < 3; i++) {
        fs.push_back(std::async(std::launch::async, [&] { return db->Purge({k}, nullptr); }));
      }
      std::this_thread::sleep_for(std::chrono::microseconds(rng.Below(3000)));
      Must(db->Close(), "Close");
      for (auto& f : fs) {
        Status s = f.get();
        BOOST_TEST((s.ok() || s.Is(Code::kClosed)));
      }
      db.reset();
      // Whatever happened, the next Open leaves either the key or no trace of it, and
      // after a second Purge there is none.
      db = OpenDB(dir.path(), o);
      std::string got;
      Status s = db->Get(k, &got);
      BOOST_TEST((s.ok() || s.Is(Code::kNotFound)));
      if (s.Is(Code::kNotFound)) {
        RequireAbsent(dir.path(), v, "value");
        RequireAbsent(dir.path(), k, "key");
      }
      Must(db->Purge({k}, nullptr), "Purge");
      RequireAbsent(dir.path(), v, "value");
    }
  }
}

BOOST_AUTO_TEST_CASE(randomized_against_a_map) {
  for (int seed = 1; seed <= 5; seed++) {
    BOOST_TEST_CONTEXT("seed " << seed) {
      testutil::TempDir dir;
      Options o = Small(seed % 3 == 0 ? SyncMode::kNever : SyncMode::kAlways);
      o.inline_background = seed % 2 == 0;
      o.disable_auto_compaction = seed == 5;
      o.max_table_bytes = 1024 + 512 * seed;
      auto db = OpenDB(dir.path(), o);
      Rng rng(1000 + seed);
      std::map<std::string, std::string> model;
      std::map<std::string, std::vector<std::string>> history;  // every value a key ever had
      std::vector<std::string> keys;
      for (int i = 0; i < 40; i++) keys.push_back("rk-" + rng.Token());
      for (int step = 0; step < 220; step++) {
        const std::string& k = keys[rng.Below(keys.size())];
        switch (rng.Below(12)) {
          case 0:
          case 1:
          case 2:
          case 3:
          case 4: {
            std::string v = NewValue(rng);
            Must(db->Put(k, v), "Put");
            model[k] = v;
            history[k].push_back(v);
            break;
          }
          case 5:
            Must(db->Delete(k), "Delete");
            model.erase(k);
            break;
          case 6:
            Must(db->Flush(), "Flush");
            break;
          case 7:
            if (rng.Below(4) == 0) Must(db->Compact(), "Compact");
            break;
          case 8:
          case 9:
          case 10: {
            std::vector<std::string> doomed = {k};
            if (rng.Below(3) == 0) doomed.push_back(keys[rng.Below(keys.size())]);
            Must(db->Purge(doomed, nullptr), "Purge");
            for (const std::string& d : doomed) {
              model.erase(d);
              RequireAbsent(dir.path(), d, "purged key");
              for (const std::string& v : history[d]) RequireAbsent(dir.path(), v, "purged value");
              history[d].clear();
            }
            break;
          }
          default:
            if (rng.Below(5) == 0) {
              Must(db->Close(), "Close");
              db = OpenDB(dir.path(), o);
            }
            break;
        }
        if (step % 25 == 0) BOOST_REQUIRE(ScanAll(*db) == model);
      }
      BOOST_REQUIRE(ScanAll(*db) == model);
      for (const auto& [k, v] : model) CheckGet(*db, k, v);
    }
  }
}

BOOST_AUTO_TEST_SUITE_END()
