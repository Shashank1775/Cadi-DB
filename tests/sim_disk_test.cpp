#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "lsm/db.h"
#include "lsm/file.h"
#include "sim/sim_disk.h"
#include "test_util.h"

using namespace sim;
using lsm::DB;
using lsm::Options;
using lsm::Status;
using testutil::Fmt;

namespace {

constexpr Survival kAllModes[] = {Survival::kSyncedOnly, Survival::kNamesOnly, Survival::kTorn,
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

// Rig drives a SimDisk by hand, the way the engine's file calls would.
struct Rig {
  testutil::TempDir tmp;
  std::string dir = tmp.Sub("db");
  SimDisk disk;

  Rig() : disk((std::filesystem::create_directory(dir), dir)) {}

  std::string P(const std::string& name) const { return dir + "/" + name; }
  void Create(const std::string& n) { disk.OnCreate(P(n)); }
  void Append(const std::string& n, const std::string& d) { disk.OnAppend(P(n), d); }
  void Sync(const std::string& n) { disk.OnSync(P(n)); }
  void Rename(const std::string& a, const std::string& b) { disk.OnRename(P(a), P(b)); }
  void Remove(const std::string& n) { disk.OnRemove(P(n)); }
  void SyncDir() { disk.OnSyncDir(dir); }
  DiskImage After(Survival s) const { return disk.ImageAfter(disk.Events().size(), s); }
};

DiskImage Img(std::initializer_list<std::pair<const std::string, std::string>> files) {
  return DiskImage(files);
}

#define CHECK_IMAGE(rig, mode, ...) \
  BOOST_TEST_CONTEXT(ModeName(mode)) { BOOST_TEST((rig).After(mode) == Img(__VA_ARGS__)); }

}  // namespace

BOOST_AUTO_TEST_SUITE(sim_disk)

BOOST_AUTO_TEST_CASE(unsynced_name_of_a_synced_file) {
  Rig r;
  r.Create("a");
  r.Append("a", "hello");
  r.Sync("a");  // the bytes are durable, the name is not
  CHECK_IMAGE(r, Survival::kSyncedOnly, {});
  CHECK_IMAGE(r, Survival::kNamesOnly, {{"a", "hello"}});
  CHECK_IMAGE(r, Survival::kTorn, {{"a", "hello"}});
  CHECK_IMAGE(r, Survival::kEverything, {{"a", "hello"}});
  r.SyncDir();
  for (Survival s : kAllModes) CHECK_IMAGE(r, s, {{"a", "hello"}});
  BOOST_TEST(r.disk.SyncedBytes("a") == 5u);
  BOOST_TEST(r.disk.SyncedBytes("missing") == 0u);
}

BOOST_AUTO_TEST_CASE(synced_name_with_unsynced_bytes) {
  Rig r;
  r.Create("a");
  r.SyncDir();
  r.Append("a", "unsynced");
  CHECK_IMAGE(r, Survival::kSyncedOnly, {{"a", ""}});
  CHECK_IMAGE(r, Survival::kNamesOnly, {{"a", ""}});
  CHECK_IMAGE(r, Survival::kTorn, {{"a", "unsy"}});
  CHECK_IMAGE(r, Survival::kEverything, {{"a", "unsynced"}});
}

BOOST_AUTO_TEST_CASE(rename_not_fsynced_brings_back_the_old_target) {
  Rig r;
  r.Create("MANIFEST");
  r.Append("MANIFEST", "old");
  r.Sync("MANIFEST");
  r.SyncDir();
  r.Create("MANIFEST.tmp");
  r.Append("MANIFEST.tmp", "new");
  r.Sync("MANIFEST.tmp");
  r.Rename("MANIFEST.tmp", "MANIFEST");
  CHECK_IMAGE(r, Survival::kSyncedOnly, {{"MANIFEST", "old"}});
  CHECK_IMAGE(r, Survival::kNamesOnly, {{"MANIFEST", "new"}});
  CHECK_IMAGE(r, Survival::kTorn, {{"MANIFEST", "new"}});
  CHECK_IMAGE(r, Survival::kEverything, {{"MANIFEST", "new"}});
  r.SyncDir();
  for (Survival s : kAllModes) CHECK_IMAGE(r, s, {{"MANIFEST", "new"}});
}

BOOST_AUTO_TEST_CASE(renamed_file_with_unsynced_contents_is_empty_when_names_survive) {
  Rig r;
  r.Create("tmp");
  r.Append("tmp", "data");  // never fsynced
  r.Rename("tmp", "final");
  r.SyncDir();
  CHECK_IMAGE(r, Survival::kSyncedOnly, {{"final", ""}});
  CHECK_IMAGE(r, Survival::kTorn, {{"final", "da"}});
  CHECK_IMAGE(r, Survival::kEverything, {{"final", "data"}});
}

BOOST_AUTO_TEST_CASE(unlink_not_fsynced_brings_the_file_back) {
  Rig r;
  r.Create("a");
  r.Append("a", "abc");
  r.Sync("a");
  r.SyncDir();
  r.Remove("a");
  CHECK_IMAGE(r, Survival::kSyncedOnly, {{"a", "abc"}});
  CHECK_IMAGE(r, Survival::kNamesOnly, {});
  CHECK_IMAGE(r, Survival::kTorn, {});
  CHECK_IMAGE(r, Survival::kEverything, {});
  r.SyncDir();
  for (Survival s : kAllModes) CHECK_IMAGE(r, s, {});
  BOOST_TEST(r.disk.SyncedBytes("a") == 0u);
}

BOOST_AUTO_TEST_CASE(recreated_name_keeps_the_old_file_until_the_directory_is_synced) {
  Rig r;
  r.Create("a");
  r.Append("a", "old");
  r.Sync("a");
  r.SyncDir();
  r.Create("a");  // truncates: a new inode takes the name
  r.Append("a", "new");
  r.Sync("a");
  CHECK_IMAGE(r, Survival::kSyncedOnly, {{"a", "old"}});
  CHECK_IMAGE(r, Survival::kNamesOnly, {{"a", "new"}});
  CHECK_IMAGE(r, Survival::kEverything, {{"a", "new"}});
  r.SyncDir();
  CHECK_IMAGE(r, Survival::kSyncedOnly, {{"a", "new"}});
}

BOOST_AUTO_TEST_CASE(directory_operations_apply_in_order) {
  Rig r;
  r.Create("a");
  r.Append("a", "x");
  r.Sync("a");
  r.Rename("a", "b");
  r.Remove("b");
  r.Create("b");
  r.Append("b", "y");
  r.Sync("b");
  CHECK_IMAGE(r, Survival::kSyncedOnly, {});
  CHECK_IMAGE(r, Survival::kNamesOnly, {{"b", "y"}});
  r.SyncDir();
  CHECK_IMAGE(r, Survival::kSyncedOnly, {{"b", "y"}});
}

BOOST_AUTO_TEST_CASE(torn_tail_keeps_half_of_the_unsynced_bytes) {
  Rig r;
  r.Create("a");
  r.Append("a", "0123456789");
  r.Sync("a");
  r.Append("a", "abc");
  r.Append("a", "defg");  // 7 unsynced bytes: floor(7 / 2) = 3 survive
  r.Create("b");
  r.Append("b", "z");  // 1 unsynced byte: none survive
  r.SyncDir();
  CHECK_IMAGE(r, Survival::kSyncedOnly, {{"a", "0123456789"}, {"b", ""}});
  CHECK_IMAGE(r, Survival::kNamesOnly, {{"a", "0123456789"}, {"b", ""}});
  CHECK_IMAGE(r, Survival::kTorn, {{"a", "0123456789abc"}, {"b", ""}});
  CHECK_IMAGE(r, Survival::kEverything, {{"a", "0123456789abcdefg"}, {"b", "z"}});
}

BOOST_AUTO_TEST_CASE(image_after_zero_and_all_events) {
  Rig r;
  // A file that exists before the SimDisk is created counts as durable. Build a fresh disk.
  testutil::WriteFile(r.P("old"), "kept");
  SimDisk disk(r.dir);
  disk.OnCreate(r.P("n"));
  disk.OnAppend(r.P("n"), "12");
  disk.OnSync(r.P("n"));
  disk.OnSyncDir(r.dir);
  BOOST_REQUIRE(disk.Events().size() == 4u);
  for (Survival s : kAllModes) {
    BOOST_TEST_CONTEXT(ModeName(s)) {
      BOOST_TEST(disk.ImageAfter(0, s) == Img({{"old", "kept"}}));
      BOOST_TEST(disk.ImageAfter(4, s) == Img({{"old", "kept"}, {"n", "12"}}));
      BOOST_TEST(disk.ImageAfter(1000, s) == disk.ImageAfter(4, s));  // clamped
    }
  }
  BOOST_TEST(disk.ImageAfter(1, Survival::kEverything) == Img({{"old", "kept"}, {"n", ""}}));
  BOOST_TEST(disk.ImageAfter(2, Survival::kEverything) == Img({{"old", "kept"}, {"n", "12"}}));
  BOOST_TEST(disk.ImageAfter(2, Survival::kSyncedOnly) == Img({{"old", "kept"}}));

  disk.BeginTrace();
  BOOST_TEST(disk.Events().empty());
  BOOST_TEST(disk.ImageAfter(0, Survival::kSyncedOnly) ==
             disk.ImageAfter(0, Survival::kEverything));
  BOOST_TEST(disk.ImageAfter(0, Survival::kEverything) == Img({{"old", "kept"}, {"n", "12"}}));
}

BOOST_AUTO_TEST_CASE(events_are_recorded_and_other_directories_are_ignored) {
  Rig r;
  r.Create("a");
  r.Append("a", "xyz");
  r.Sync("a");
  r.Rename("a", "b");
  r.Remove("b");
  r.SyncDir();
  r.disk.OnCreate("/somewhere/else/a");
  r.disk.OnSyncDir("/somewhere/else");
  r.disk.OnAppend(r.dir + "/sub/dir/file", "q");  // nested: not directly inside
  r.disk.OnSyncDir(r.dir + "/");                  // a trailing slash is the same directory
  std::vector<DiskEvent> want = {
      {DiskEvent::Op::kCreate, "a", "", 0}, {DiskEvent::Op::kAppend, "a", "", 3},
      {DiskEvent::Op::kSync, "a", "", 0},   {DiskEvent::Op::kRename, "a", "b", 0},
      {DiskEvent::Op::kRemove, "b", "", 0}, {DiskEvent::Op::kSyncDir, "", "", 0},
      {DiskEvent::Op::kSyncDir, "", "", 0},
  };
  BOOST_TEST((r.disk.Events() == want));
  BOOST_TEST(std::string(OpName(DiskEvent::Op::kCreate)) == "create");
  BOOST_TEST(std::string(OpName(DiskEvent::Op::kAppend)) == "append");
  BOOST_TEST(std::string(OpName(DiskEvent::Op::kSync)) == "sync");
  BOOST_TEST(std::string(OpName(DiskEvent::Op::kRename)) == "rename");
  BOOST_TEST(std::string(OpName(DiskEvent::Op::kRemove)) == "remove");
  BOOST_TEST(std::string(OpName(DiskEvent::Op::kSyncDir)) == "syncdir");
}

BOOST_AUTO_TEST_CASE(write_image_replaces_stale_files) {
  testutil::TempDir tmp;
  std::string dir = tmp.Sub("img");
  BOOST_REQUIRE(lsm::CreateDirAll(dir).ok());
  testutil::WriteFile(dir + "/stale", "old");
  testutil::WriteFile(dir + "/keep", "old contents");
  BOOST_REQUIRE(WriteImage(Img({{"keep", "new"}, {"empty", ""}}), dir).ok());
  std::vector<std::string> names;
  BOOST_REQUIRE(lsm::ListDir(dir, &names).ok());
  std::sort(names.begin(), names.end());
  BOOST_TEST((names == std::vector<std::string>{"empty", "keep"}));
  BOOST_TEST(testutil::ReadFile(dir + "/keep") == "new");
  BOOST_TEST(testutil::ReadFile(dir + "/empty") == "");

  std::string fresh = tmp.Sub("a/b/fresh");  // created when missing
  BOOST_REQUIRE(WriteImage(Img({{"f", "1"}}), fresh).ok());
  BOOST_TEST(testutil::ReadFile(fresh + "/f") == "1");
}

BOOST_AUTO_TEST_CASE(file_observer_reports_the_engine_s_calls) {
  testutil::TempDir tmp;
  std::string dir = tmp.Sub("db");
  BOOST_REQUIRE(lsm::CreateDirAll(dir).ok());
  SimDisk disk(dir);
  lsm::SetFileObserver(&disk);
  {
    std::unique_ptr<lsm::WritableFile> f;
    BOOST_REQUIRE(lsm::WritableFile::Create(dir + "/f", 1024, &f).ok());
    BOOST_REQUIRE(f->Append("abc").ok());
    BOOST_REQUIRE(f->Append("de").ok());
    BOOST_TEST(disk.Events().size() == 1u);  // still buffered: nothing was written
    BOOST_REQUIRE(f->Flush().ok());
    BOOST_REQUIRE(f->Sync().ok());
    BOOST_REQUIRE(f->Close().ok());
    BOOST_REQUIRE(lsm::RenameFile(dir + "/f", dir + "/g").ok());
    BOOST_REQUIRE(lsm::SyncDir(dir).ok());
    BOOST_REQUIRE(lsm::RemoveFile(dir + "/missing").ok());  // ENOENT: not reported
    BOOST_REQUIRE(lsm::RemoveFile(dir + "/g").ok());
  }
  lsm::SetFileObserver(nullptr);
  std::vector<DiskEvent> want = {
      {DiskEvent::Op::kCreate, "f", "", 0}, {DiskEvent::Op::kAppend, "f", "", 5},
      {DiskEvent::Op::kSync, "f", "", 0},   {DiskEvent::Op::kRename, "f", "g", 0},
      {DiskEvent::Op::kSyncDir, "", "", 0}, {DiskEvent::Op::kRemove, "g", "", 0},
  };
  BOOST_TEST((disk.Events() == want));
}

// Inline mode must do the same file operations in the same order every time.
namespace {

Options InlineSyncOptions() {
  Options o;
  o.inline_background = true;
  o.memtable_size = 300;
  o.tier_fanout = 3;
  return o;
}

std::string KeyOf(int i) { return Fmt("key%02d", i); }
std::string ValueOf(int i) { return Fmt("value-%03d-", i) + std::string(24, 'a' + i % 26); }

// RunWorkload does 60 puts and deletes over 12 keys and calls after_op(i) after each
// acknowledged one. Flushes and compactions happen inside the calls.
template <typename F>
void RunWorkload(DB& db, F&& after_op) {
  for (int i = 0; i < 60; i++) {
    Status s =
        (i % 5 == 4) ? db.Delete(KeyOf((i * 7) % 12)) : db.Put(KeyOf((i * 5) % 12), ValueOf(i));
    BOOST_REQUIRE_MESSAGE(s.ok(), "op " << i << ": " << s.ToString());
    after_op(i);
  }
}

}  // namespace

BOOST_AUTO_TEST_CASE(inline_mode_is_deterministic) {
  std::vector<DiskEvent> runs[2];
  for (auto& run : runs) {
    testutil::TempDir tmp;
    std::string dir = tmp.Sub("db");
    BOOST_REQUIRE(lsm::CreateDirAll(dir).ok());
    SimDisk disk(dir);
    lsm::SetFileObserver(&disk);
    {
      auto db = testutil::OpenDB(dir, InlineSyncOptions());
      RunWorkload(*db, [](int) {});
      BOOST_REQUIRE(db->Close().ok());
    }
    lsm::SetFileObserver(nullptr);
    run = disk.Events();
  }
  BOOST_REQUIRE(runs[0].size() > 100u);
  BOOST_TEST((runs[0] == runs[1]));
}

// The engine without Purge: crash after every single file operation, in every way, and
// check what Open recovers. Every acknowledged write must be there, and the state must be
// exactly the one after some whole operation, never a mixture.
BOOST_AUTO_TEST_CASE(crash_at_every_operation_loses_nothing_acknowledged) {
  using Model = std::map<std::string, std::string>;
  testutil::TempDir tmp;
  std::string dir = tmp.Sub("db");
  BOOST_REQUIRE(lsm::CreateDirAll(dir).ok());
  SimDisk disk(dir);
  lsm::SetFileObserver(&disk);

  // models[k] is the state after k operations; acked[k] the event count when op k returned.
  std::vector<Model> models(1);
  std::vector<size_t> acked;
  {
    auto db = testutil::OpenDB(dir, InlineSyncOptions());
    disk.BeginTrace();
    Model cur;
    RunWorkload(*db, [&](int op) {
      if (op % 5 == 4) {
        cur.erase(KeyOf((op * 7) % 12));
      } else {
        cur[KeyOf((op * 5) % 12)] = ValueOf(op);
      }
      models.push_back(cur);
      acked.push_back(disk.Events().size());
    });
    BOOST_REQUIRE(db->Close().ok());
  }
  lsm::SetFileObserver(nullptr);
  const size_t total = disk.Events().size();
  BOOST_REQUIRE(total > 200u);

  auto recovered = [&](const DiskImage& image, Model* out) {
    std::string where = tmp.Sub("image");
    BOOST_REQUIRE(WriteImage(image, where).ok());
    Options o = InlineSyncOptions();
    std::unique_ptr<DB> db;
    Status s = DB::Open(where, o, &db);
    BOOST_REQUIRE_MESSAGE(s.ok(), "Open: " << s.ToString());
    lsm::ScanOptions so;
    so.limit = 1000;
    lsm::ScanResult res;
    BOOST_REQUIRE(db->Scan(so, &res).ok());
    out->clear();
    for (const lsm::KV& kv : res.items) (*out)[kv.key] = kv.value;
    for (int k = 0; k < 12; k++) {  // Get agrees with Scan
      std::string v;
      Status g = db->Get(KeyOf(k), &v);
      BOOST_REQUIRE(g.ok() == (out->count(KeyOf(k)) == 1));
      if (g.ok()) BOOST_REQUIRE(v == out->at(KeyOf(k)));
    }
    BOOST_REQUIRE(db->Close().ok());
  };

  size_t opened = 0;
  for (Survival s : kAllModes) {
    DiskImage last;
    bool have_last = false;
    for (size_t n = 0; n <= total; n++) {
      DiskImage image = disk.ImageAfter(n, s);
      if (have_last && image == last) continue;  // the same files give the same answer
      last = image;
      have_last = true;
      // Operations whose acknowledgement came by event n are durable; the next may be.
      size_t done = 0;
      while (done < acked.size() && acked[done] <= n) done++;
      Model got;
      recovered(image, &got);
      opened++;
      bool ok = got == models[done] || (done < acked.size() && got == models[done + 1]);
      BOOST_REQUIRE_MESSAGE(ok, "after " << n << " of " << total << " events (" << ModeName(s)
                                         << "): recovered " << got.size() << " keys, "
                                         << done << " operations were acknowledged");
    }
  }
  BOOST_TEST_MESSAGE("opened " << opened << " distinct crash images");
}

BOOST_AUTO_TEST_SUITE_END()
