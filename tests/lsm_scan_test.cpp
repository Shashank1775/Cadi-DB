#include <boost/test/unit_test.hpp>

#include <map>

#include "lsm/db.h"
#include "test_util.h"

using namespace lsm;
using testutil::Fmt;
using testutil::OpenDB;

namespace {

using Strs = std::vector<std::string>;

void Must(const Status& s, const char* what) { BOOST_REQUIRE_MESSAGE(s.ok(), what << ": " << s.ToString()); }

Strs KeysOf(const std::vector<KV>& items) {
  Strs out;
  for (const auto& it : items) out.push_back(it.key);
  return out;
}

std::pair<Strs, Strs> PageAll(DB& db, ScanOptions opts) {
  Strs keys, vals;
  for (int iter = 0;; iter++) {
    BOOST_REQUIRE_MESSAGE(iter <= 100000, "pagination did not terminate");
    ScanResult r;
    Must(db.Scan(opts, &r), "Scan");
    for (const auto& it : r.items) {
      keys.push_back(it.key);
      vals.push_back(it.value);
    }
    if (!r.has_next) return {keys, vals};
    opts.start = r.next;
  }
}

ScanOptions SO(std::string start, std::string end, std::string prefix, int limit = 0) {
  ScanOptions o;
  o.start = std::move(start);
  o.end = std::move(end);
  o.prefix = std::move(prefix);
  o.limit = limit;
  return o;
}

std::string Key(int i) { return Fmt("key%08d", i); }

}  // namespace

BOOST_AUTO_TEST_SUITE(scan)

BOOST_AUTO_TEST_CASE(bounds) {
  testutil::TempDir dir;
  auto db = OpenDB(dir.path());
  Strs all = {"a", "ab", "a\xff", "a\xffz", "b", "b\xff\xff", "c", "\xff", "\xff\xff"};
  Batch b;
  for (const auto& k : all) b.Put(k, "v");
  Must(db->Write(b), "Write");
  struct Case {
    const char* name;
    ScanOptions opts;
    Strs want;
  };
  std::vector<Case> cases = {
      {"all", SO("", "", ""), all},
      {"start inclusive", SO("b", "", ""), {"b", "b\xff\xff", "c", "\xff", "\xff\xff"}},
      {"end exclusive", SO("a", "b", ""), {"a", "ab", "a\xff", "a\xffz"}},
      {"prefix a", SO("", "", "a"), {"a", "ab", "a\xff", "a\xffz"}},
      {"prefix a\\xff", SO("", "", "a\xff"), {"a\xff", "a\xffz"}},
      {"prefix b with start ab", SO("ab", "", "b"), {"b", "b\xff\xff"}},
      {"prefix a with end a\\xff", SO("", "a\xff", "a"), {"a", "ab"}},
      {"prefix \\xff", SO("", "", "\xff"), {"\xff", "\xff\xff"}},
      {"prefix \\xff\\xff", SO("", "", "\xff\xff"), {"\xff\xff"}},
      {"prefix no match", SO("", "", "zz"), {}},
  };
  for (const auto& c : cases) {
    ScanResult r;
    Must(db->Scan(c.opts, &r), c.name);
    BOOST_TEST((KeysOf(r.items) == c.want), c.name);
    BOOST_TEST(!r.has_next, c.name);
  }
  for (const char* end : {"b", "c"}) {
    ScanResult r;
    Must(db->Scan(SO("c", end, ""), &r), "start >= end");
    BOOST_TEST(r.items.empty());
    BOOST_TEST(!r.has_next);
  }
}

BOOST_AUTO_TEST_CASE(empty_db) {
  testutil::TempDir dir;
  auto db = OpenDB(dir.path());
  ScanResult r;
  Must(db->Scan({}, &r), "Scan");
  BOOST_TEST(r.items.empty());
  BOOST_TEST(!r.has_next);
}

BOOST_AUTO_TEST_CASE(limit) {
  testutil::TempDir dir;
  auto db = OpenDB(dir.path());
  for (int start = 0; start < 10050; start += 1000) {
    Batch b;
    for (int i = start; i < start + 1000 && i < 10050; i++) b.Put(Fmt("k%06d", i), "v");
    Must(db->Write(b), "Write");
  }
  ScanResult r;
  Must(db->Scan({}, &r), "default");
  BOOST_TEST(r.items.size() == static_cast<size_t>(kDefaultScanLimit));
  BOOST_TEST(r.has_next);
  BOOST_TEST(r.next == Fmt("k%06d", kDefaultScanLimit));
  Must(db->Scan(SO("", "", "", 20000), &r), "clamped");
  BOOST_TEST(r.items.size() == static_cast<size_t>(kMaxScanLimit));
  BOOST_TEST(r.has_next);
  ScanOptions o = SO("", "", "", 3);
  o.keys_only = true;
  Must(db->Scan(o, &r), "keys only");
  BOOST_REQUIRE(r.items.size() == 3u);
  for (const auto& it : r.items) BOOST_TEST(it.value.empty());
}

BOOST_AUTO_TEST_CASE(tombstones_hidden) {
  testutil::TempDir dir;
  Options opts;
  opts.disable_auto_compaction = true;
  auto db = OpenDB(dir.path(), opts);
  for (int i = 0; i < 100; i++) Must(db->Put(Key(i), "v"), "Put");
  Must(db->Flush(), "Flush");
  for (int i = 0; i < 100; i += 3) Must(db->Delete(Key(i)), "Delete");
  Must(db->Flush(), "Flush 2");
  for (int i = 0; i < 100; i += 5) Must(db->Delete(Key(i)), "Delete mem");
  Strs want;
  for (int i = 0; i < 100; i++) {
    if (i % 3 != 0 && i % 5 != 0) want.push_back(Key(i));
  }
  ScanResult r;
  Must(db->Scan(SO("", "", "", 1000), &r), "Scan");
  BOOST_TEST(!r.has_next);
  BOOST_TEST((KeysOf(r.items) == want));
  for (const auto& it : r.items) BOOST_TEST(it.value == "v");
}

BOOST_AUTO_TEST_CASE(pagination_across_sources) {
  testutil::TempDir dir;
  Options opts;
  opts.memtable_size = 4 << 10;
  opts.disable_auto_compaction = true;
  auto db = OpenDB(dir.path(), opts);
  const int n = 200;
  auto key = [](int i) { return Fmt("k%03d", i); };
  std::map<std::string, std::string> model;
  for (int i = 0; i < n; i++) {
    model[key(i)] = "base";
    Must(db->Put(key(i), "base"), "Put base");
  }
  Must(db->Flush(), "Flush");
  for (int i = 0; i < n; i++) {
    if (i % 7 == 0) {
      model[key(i)] = Fmt("new%d", i);
      Must(db->Put(key(i), model[key(i)]), "Put new");
    } else if (i % 11 == 0) {
      model.erase(key(i));
      Must(db->Delete(key(i)), "Delete");
    }
  }
  Strs want_keys, want_vals;
  for (const auto& [k, v] : model) {
    want_keys.push_back(k);
    want_vals.push_back(v);
  }
  auto [keys, vals] = PageAll(*db, SO("", "", "", 7));
  BOOST_TEST((keys == want_keys));
  BOOST_TEST((vals == want_vals));
  Strs pk, pv;
  for (size_t i = 0; i < want_keys.size(); i++) {
    if (want_keys[i].rfind("k01", 0) == 0) {
      pk.push_back(want_keys[i]);
      pv.push_back(want_vals[i]);
    }
  }
  auto [keys2, vals2] = PageAll(*db, SO("", "", "k01", 7));
  BOOST_TEST((keys2 == pk));
  BOOST_TEST((vals2 == pv));
}

BOOST_AUTO_TEST_CASE(truncated_memtable_copy) {
  testutil::TempDir dir;
  Options opts;
  opts.disable_auto_compaction = true;
  auto db = OpenDB(dir.path(), opts);
  auto key = [](int i) { return Fmt("t%04d", i); };
  for (int i = 0; i < 400; i++) Must(db->Put(key(i), "v"), "Put");
  Must(db->Flush(), "Flush");
  for (int i = 0; i < 60; i++) Must(db->Delete(key(i)), "Delete");
  Must(db->Put(key(200), "new"), "Put overwrite");
  Strs want, want_vals;
  for (int i = 60; i < 400; i++) {
    want.push_back(key(i));
    want_vals.push_back(i == 200 ? "new" : "v");
  }
  auto [keys, vals] = PageAll(*db, SO("", "", "", 5));
  BOOST_TEST((keys == want));
  BOOST_TEST((vals == want_vals));
}

BOOST_AUTO_TEST_CASE(across_split_tables) {
  testutil::TempDir dir;
  Options opts;
  opts.disable_auto_compaction = true;
  opts.sync_mode = SyncMode::kNever;
  opts.block_size = 128;
  opts.max_table_bytes = 1024;
  auto db = OpenDB(dir.path(), opts);
  auto key = [](int i) { return Fmt("t%04d", i * 2); };  // even keys only: odd ones are gaps
  Strs want, want_vals;
  for (int i = 0; i < 300; i++) Must(db->Put(key(i), "old-value-old-value"), "Put");
  Must(db->Flush(), "Flush");
  Must(db->Compact(), "Compact");
  BOOST_REQUIRE(db->GetStats().tables > 4);
  // A newer table on top of the split run: overwrites, deletes and keys in the gaps.
  for (int i = 0; i < 300; i += 25) Must(db->Put(key(i), "new"), "Put");
  for (int i = 10; i < 300; i += 30) Must(db->Delete(key(i)), "Delete");
  Must(db->Put("t0003", "gap"), "Put");
  Must(db->Flush(), "Flush");
  std::map<std::string, std::string> model;
  for (int i = 0; i < 300; i++) model[key(i)] = "old-value-old-value";
  for (int i = 0; i < 300; i += 25) model[key(i)] = "new";
  for (int i = 10; i < 300; i += 30) model.erase(key(i));
  model["t0003"] = "gap";
  for (const auto& [k, v] : model) {
    want.push_back(k);
    want_vals.push_back(v);
  }

  for (int limit : {1, 3, 7, 50, 1000}) {
    auto [keys, vals] = PageAll(*db, SO("", "", "", limit));
    BOOST_TEST((keys == want), "limit " << limit);
    BOOST_TEST((vals == want_vals), "limit " << limit);
  }
  // Start keys that fall between keys, so possibly between two tables of the run.
  for (int start = 0; start < 600; start += 7) {
    std::string s = Fmt("t%04d", start);
    auto [keys, vals] = PageAll(*db, SO(s, "", "", 11));
    Strs expect;
    for (const auto& [k, v] : model) {
      if (k >= s) expect.push_back(k);
    }
    BOOST_TEST((keys == expect), "start " << s);
  }
  // Prefix and end bound.
  auto [pk, pv] = PageAll(*db, SO("", "", "t01", 4));
  Strs expect;
  for (const auto& [k, v] : model) {
    if (k.rfind("t01", 0) == 0) expect.push_back(k);
  }
  BOOST_TEST((pk == expect));
  auto [ek, ev] = PageAll(*db, SO("t0100", "t0300", "", 9));
  expect.clear();
  for (const auto& [k, v] : model) {
    if (k >= "t0100" && k < "t0300") expect.push_back(k);
  }
  BOOST_TEST((ek == expect));
}

BOOST_AUTO_TEST_SUITE_END()
