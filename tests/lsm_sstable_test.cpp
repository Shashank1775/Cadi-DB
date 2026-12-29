#include <boost/test/unit_test.hpp>

#include <sys/stat.h>

#include <array>
#include <atomic>
#include <thread>

#include "lsm/coding.h"
#include "lsm/bloom.h"
#include "lsm/counters.h"
#include "lsm/file.h"
#include "lsm/sstable.h"
#include "test_util.h"

using namespace lsm;
using testutil::Fmt;

namespace {

// TKey is the i-th test key.
std::string TKey(int i) { return Fmt("k%06d", i); }

// TEntry is the i-th test entry: every 7th is a tombstone, others have sizes 0..199.
std::pair<uint8_t, std::string> TEntry(int i) {
  if (i % 7 == 0) return {kKindDelete, ""};
  return {kKindPut, std::string((i * 37) % 200, static_cast<char>('a' + i % 26))};
}

int64_t BuildTable(const std::string& path, int n, int block_size, int bloom_bits) {
  std::unique_ptr<TableWriter> w;
  BOOST_REQUIRE(TableWriter::Create(path, block_size, bloom_bits, &w).ok());
  for (int i = 0; i < n; i++) {
    auto [kind, v] = TEntry(i);
    BOOST_REQUIRE(w->Add(kind, TKey(i), v).ok());
  }
  int64_t size = 0;
  BOOST_REQUIRE(w->Finish(&size).ok());
  return size;
}

TablePtr OpenTable(const std::string& path, uint64_t num) {
  TablePtr t;
  Status s = Table::Open(path, num, &t);
  BOOST_REQUIRE_MESSAGE(s.ok(), s.ToString());
  return t;
}

std::array<uint64_t, 6> Footer(const std::string& raw) {
  std::array<uint64_t, 6> out;
  const char* foot = raw.data() + raw.size() - kFooterSize;
  for (int i = 0; i < 6; i++) out[i] = GetFixed64(foot + i * 8);
  return out;
}

struct GetResult {
  Status s;
  bool found = false;
  uint8_t kind = 0;
  std::string value;
};

GetResult Get(const Table& t, std::string_view key, bool bloom, CounterSet* c) {
  GetResult r;
  r.s = t.Get(key, BloomHash(key), bloom, c, &r.found, &r.kind, &r.value);
  return r;
}

uint64_t L(const std::atomic<uint64_t>& a) { return a.load(); }

std::string CorruptCopy(const testutil::TempDir& dir, const std::string& src,
                        const std::function<void(std::string&)>& mutate) {
  std::string raw = testutil::ReadFile(src);
  mutate(raw);
  std::string dst = dir.Sub("bad.sst");
  testutil::WriteFile(dst, raw);
  return dst;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(sstable)

BOOST_AUTO_TEST_CASE(round_trip) {
  testutil::TempDir dir;
  std::string path = SstFileName(dir.path(), 7);
  const int n = 5000;
  int64_t size = BuildTable(path, n, 256, 10);
  struct stat st;
  BOOST_REQUIRE(stat(path.c_str(), &st) == 0);
  BOOST_TEST(st.st_size == size);

  TablePtr tb = OpenTable(path, 7);
  BOOST_TEST(tb->num == 7u);
  BOOST_TEST(tb->size == size);
  BOOST_TEST(tb->entry_count == n);
  BOOST_TEST(tb->smallest == TKey(0));
  BOOST_TEST(tb->largest == TKey(n - 1));
  BOOST_TEST(tb->index.size() > 1u);
  BOOST_TEST(tb->has_bloom);

  std::string raw = testutil::ReadFile(path);
  BOOST_TEST(raw.substr(raw.size() - 8) == "CADICONT");
  auto f = Footer(raw);
  uint64_t bloom_off = f[0], bloom_len = f[1], index_off = f[2], index_len = f[3];
  BOOST_TEST(bloom_len != 0u);
  BOOST_TEST(bloom_off != 0u);
  BOOST_TEST(bloom_off + bloom_len + 4 == index_off);
  BOOST_TEST(index_off + index_len + 4 == raw.size() - kFooterSize);
  BOOST_TEST(f[4] == static_cast<uint64_t>(n));
  BOOST_TEST(f[5] == kTableMagic);
  BOOST_TEST(tb->bloom == raw.substr(bloom_off, bloom_len));

  CounterSet c;
  for (int i = 0; i < n; i++) {
    auto [want_kind, want] = TEntry(i);
    GetResult r = Get(*tb, TKey(i), true, &c);
    BOOST_REQUIRE(r.s.ok());
    BOOST_REQUIRE(r.found);
    BOOST_REQUIRE(r.kind == want_kind);
    BOOST_REQUIRE(r.value == want);
  }

  for (const char* k : {"a", "k000001a", "k002500z", "k004999zz", "k005000", "z"}) {
    GetResult r = Get(*tb, k, true, nullptr);
    BOOST_TEST((r.s.ok() && !r.found), k);
    r = Get(*tb, k, false, nullptr);
    BOOST_TEST((r.s.ok() && !r.found), k);
  }

  auto it = tb->NewIterator({});
  int i = 0;
  for (; it->Valid(); it->Next()) {
    BOOST_REQUIRE(it->key() == TKey(i));
    BOOST_REQUIRE(it->kind() == TEntry(i).first);
    BOOST_REQUIRE(it->value() == TEntry(i).second);
    i++;
  }
  BOOST_TEST(it->status().ok());
  BOOST_TEST(i == n);
  BOOST_TEST(it->Close().ok());
  BOOST_TEST(it->Close().ok());

  for (int start : {1234, 1235}) {
    auto it2 = tb->NewIterator(TKey(start));
    BOOST_TEST(it2->Valid());
    BOOST_TEST(it2->key() == TKey(start));
  }
  auto it3 = tb->NewIterator("k001234a");
  BOOST_TEST(it3->Valid());
  BOOST_TEST(it3->key() == TKey(1235));
  for (const char* start : {"k005000", "z"}) {
    auto it4 = tb->NewIterator(start);
    BOOST_TEST(!it4->Valid());
    BOOST_TEST(it4->Close().ok());
  }
}

BOOST_AUTO_TEST_CASE(no_filter) {
  testutil::TempDir dir;
  std::string path = SstFileName(dir.path(), 1);
  BuildTable(path, 300, 128, -1);
  TablePtr tb = OpenTable(path, 1);
  BOOST_TEST(!tb->has_bloom);
  auto f = Footer(testutil::ReadFile(path));
  BOOST_TEST(f[0] == 0u);
  BOOST_TEST(f[1] == 0u);
  CounterSet c;
  GetResult r = Get(*tb, TKey(0), true, &c);
  BOOST_TEST(r.s.ok());
  BOOST_TEST(r.found);
  BOOST_TEST(r.kind == kKindDelete);
  BOOST_TEST(r.value.empty());
  BOOST_TEST(L(c.bloom_checks) == 0u);
  r = Get(*tb, TKey(6), true, &c);
  BOOST_TEST((r.s.ok() && r.found));
}

BOOST_AUTO_TEST_CASE(counters) {
  testutil::TempDir dir;
  std::string path = SstFileName(dir.path(), 2);
  BuildTable(path, 300, 256, 10);
  TablePtr tb = OpenTable(path, 2);
  {
    CounterSet c;
    GetResult r = Get(*tb, TKey(5), false, &c);
    BOOST_TEST((r.s.ok() && r.found));
    BOOST_TEST(L(c.table_probes) == 1u);
    BOOST_TEST(L(c.table_block_reads) == 1u);
    BOOST_TEST(L(c.bloom_checks) == 0u);
  }
  {
    CounterSet c;
    for (const char* k : {"a", "z"}) BOOST_TEST(!Get(*tb, k, true, &c).found);
    BOOST_TEST(L(c.table_probes) == 0u);
    BOOST_TEST(L(c.table_block_reads) == 0u);
    BOOST_TEST(L(c.bloom_checks) == 0u);
  }
  {
    CounterSet c;
    for (int j = 0; j < 2000; j++) {
      GetResult r = Get(*tb, Fmt("k%06da", j % 299), true, &c);
      BOOST_REQUIRE((r.s.ok() && !r.found));
    }
    BOOST_TEST(L(c.table_probes) == 2000u);
    BOOST_TEST(L(c.bloom_checks) == 2000u);
    BOOST_TEST(L(c.bloom_negatives) + L(c.bloom_false_positives) == L(c.bloom_checks));
    BOOST_TEST(L(c.table_block_reads) == L(c.bloom_false_positives));
  }
  {
    CounterSet c;
    GetResult r = Get(*tb, "k000007a", false, &c);
    BOOST_TEST((r.s.ok() && !r.found));
    BOOST_TEST(L(c.bloom_checks) == 0u);
    BOOST_TEST(L(c.bloom_false_positives) == 0u);
    BOOST_TEST(L(c.table_block_reads) == 1u);
  }
  {
    BOOST_TEST(Get(*tb, TKey(9), true, nullptr).found);
    BOOST_TEST(!Get(*tb, "k000009a", true, nullptr).found);
  }
}

BOOST_AUTO_TEST_CASE(writer_rules) {
  testutil::TempDir dir;
  std::string path = SstFileName(dir.path(), 3);
  std::unique_ptr<TableWriter> w;
  BOOST_REQUIRE(TableWriter::Create(path, 0, 10, &w).ok());
  BOOST_TEST(w->Add(kKindPut, "b", "1").ok());
  BOOST_TEST(!w->Add(kKindPut, "a", "2").ok());
  BOOST_TEST(!w->Add(kKindPut, "b", "3").ok());
  BOOST_TEST(!w->Add(kKindPut, "", "x").ok());
  BOOST_TEST(!w->Add(7, "c", "").ok());
  BOOST_TEST(w->EntryCount() == 1);
  w->Abort();
  BOOST_TEST(!FileExists(path));
}

BOOST_AUTO_TEST_CASE(finish_empty_and_abort) {
  testutil::TempDir dir;
  std::string path = SstFileName(dir.path(), 4);
  std::unique_ptr<TableWriter> w;
  BOOST_REQUIRE(TableWriter::Create(path, 0, 10, &w).ok());
  int64_t size;
  BOOST_TEST(!w->Finish(&size).ok());
  BOOST_TEST(!FileExists(path));

  std::string path2 = SstFileName(dir.path(), 5);
  BOOST_REQUIRE(TableWriter::Create(path2, 0, 10, &w).ok());
  BOOST_TEST(w->Add(kKindPut, "a", "v").ok());
  w->Abort();
  BOOST_TEST(!FileExists(path2));

  // Destroying an unfinished writer also removes the file.
  std::string path3 = SstFileName(dir.path(), 6);
  BOOST_REQUIRE(TableWriter::Create(path3, 0, 10, &w).ok());
  BOOST_TEST(w->Add(kKindPut, "a", "v").ok());
  w.reset();
  BOOST_TEST(!FileExists(path3));
}

BOOST_AUTO_TEST_CASE(corruption) {
  testutil::TempDir dir;
  std::string src = SstFileName(dir.path(), 6);
  BuildTable(src, 500, 256, 10);

  {
    testutil::TempDir d;
    std::string path = CorruptCopy(d, src, [](std::string& raw) { raw[4] ^= '\xff'; });
    TablePtr tb = OpenTable(path, 6);
    BOOST_TEST(Get(*tb, TKey(0), true, nullptr).s.Is(Code::kCorrupt));
    auto it = tb->NewIterator({});
    BOOST_TEST(!it->Valid());
    BOOST_TEST(it->status().Is(Code::kCorrupt));
    BOOST_TEST(it->Close().Is(Code::kCorrupt));
  }
  auto expect_corrupt = [&](const char* name, const std::function<void(std::string&)>& mutate) {
    testutil::TempDir d;
    std::string path = CorruptCopy(d, src, mutate);
    TablePtr tb;
    Status s = Table::Open(path, 6, &tb);
    BOOST_TEST(s.Is(Code::kCorrupt), name << ": " << s.ToString());
  };
  expect_corrupt("footer magic", [](std::string& raw) { raw.back() ^= '\xff'; });
  expect_corrupt("truncated", [](std::string& raw) { raw.resize(20); });
  expect_corrupt("index crc", [](std::string& raw) {
    auto f = Footer(raw);
    raw[f[2] + f[3]] ^= 1;
  });
  expect_corrupt("bloom crc", [](std::string& raw) {
    auto f = Footer(raw);
    raw[f[0] + f[1]] ^= 1;
  });
  TablePtr tb;
  BOOST_TEST(!Table::Open(dir.Sub("absent.sst"), 9, &tb).ok());
}

BOOST_AUTO_TEST_CASE(concurrent_gets) {
  testutil::TempDir dir;
  std::string path = SstFileName(dir.path(), 8);
  const int n = 2000;
  BuildTable(path, n, 256, 10);
  TablePtr tb = OpenTable(path, 8);
  CounterSet c;
  std::atomic<int> bad{0};
  std::vector<std::thread> ts;
  for (int g = 0; g < 8; g++) {
    ts.emplace_back([&, g] {
      for (int i = g; i < n; i += 8) {
        auto [kind, want] = TEntry(i);
        GetResult r = Get(*tb, TKey(i), true, &c);
        if (!r.s.ok() || !r.found || r.kind != kind || r.value != want) bad++;
      }
    });
  }
  for (auto& t : ts) t.join();
  BOOST_TEST(bad.load() == 0);
  BOOST_TEST(L(c.table_block_reads) == static_cast<uint64_t>(n));
}

BOOST_AUTO_TEST_CASE(obsolete_table_file_removed_on_release) {
  testutil::TempDir dir;
  std::string path = SstFileName(dir.path(), 9);
  BuildTable(path, 10, 256, 10);
  TablePtr tb = OpenTable(path, 9);
  TablePtr reader = tb;  // a reader still holds it
  tb->obsolete.store(true);
  tb.reset();
  BOOST_TEST(FileExists(path));
  BOOST_TEST(Get(*reader, TKey(1), true, nullptr).found);
  reader.reset();
  BOOST_TEST(!FileExists(path));
}

BOOST_AUTO_TEST_SUITE_END()
