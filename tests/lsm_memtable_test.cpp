#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <atomic>
#include <map>
#include <random>
#include <thread>

#include "lsm/coding.h"
#include "lsm/memtable.h"
#include "test_util.h"

using namespace lsm;
using testutil::Fmt;

namespace {

void ApplyOK(MemTable& m, const Batch& b) { BOOST_REQUIRE(m.Apply(b.Data()).ok()); }

std::pair<std::vector<std::string>, std::vector<uint8_t>> Drain(std::unique_ptr<InternalIterator> it) {
  std::vector<std::string> keys;
  std::vector<uint8_t> kinds;
  for (; it->Valid(); it->Next()) {
    keys.emplace_back(it->key());
    kinds.push_back(it->kind());
  }
  BOOST_TEST(it->status().ok());
  BOOST_TEST(it->Close().ok());
  return {keys, kinds};
}

std::vector<std::string> KeysOf(const std::vector<MemEntry>& es) {
  std::vector<std::string> out;
  for (const auto& e : es) out.emplace_back(e.key);
  return out;
}

using Keys = std::vector<std::string>;

}  // namespace

BOOST_AUTO_TEST_SUITE(memtable)

BOOST_AUTO_TEST_CASE(basics) {
  MemTable m;
  Batch b;
  b.Put("a", "1");
  b.Put("b", "2");
  b.Delete("c");
  ApplyOK(m, b);
  BOOST_TEST(m.Count() == 3);
  BOOST_TEST(m.ApproxSize() == (1 + 1 + 32) + (1 + 1 + 32) + (1 + 0 + 32));
  std::string v;
  uint8_t kind = 9;
  BOOST_TEST(m.Get("a", &v, &kind));
  BOOST_TEST(kind == kKindPut);
  BOOST_TEST(v == "1");
  BOOST_TEST(m.Get("c", &v, &kind));
  BOOST_TEST(kind == kKindDelete);
  BOOST_TEST(!m.Get("zz", &v, &kind));
  BOOST_TEST(!m.Get("aa", &v, &kind));
}

BOOST_AUTO_TEST_CASE(overwrite_accounting) {
  MemTable m;
  Batch b;
  b.Put("a", "xx");
  ApplyOK(m, b);
  BOOST_TEST(m.ApproxSize() == 1 + 2 + 32);
  b.Reset();
  b.Put("a", "yyyy");
  ApplyOK(m, b);
  BOOST_TEST(m.Count() == 1);
  BOOST_TEST(m.ApproxSize() == 1 + 2 + 32 + 2);
  b.Reset();
  b.Put("a", "");
  ApplyOK(m, b);
  std::string v = "junk";
  uint8_t kind;
  BOOST_TEST(m.Get("a", &v, &kind));
  BOOST_TEST(kind == kKindPut);
  BOOST_TEST(v.empty());
  BOOST_TEST(m.ApproxSize() == 1 + 0 + 32);
  b.Reset();
  b.Delete("a");
  ApplyOK(m, b);
  BOOST_TEST(m.Get("a", &v, &kind));
  BOOST_TEST(kind == kKindDelete);
  BOOST_TEST(m.ApproxSize() == 1 + 0 + 32);
  BOOST_TEST(m.Count() == 1);
}

BOOST_AUTO_TEST_CASE(same_batch_later_wins) {
  MemTable m;
  Batch b;
  b.Put("a", "1");
  b.Put("a", "2");
  b.Delete("a");
  ApplyOK(m, b);
  std::string v;
  uint8_t kind;
  BOOST_TEST(m.Get("a", &v, &kind));
  BOOST_TEST(kind == kKindDelete);
  BOOST_TEST(m.Count() == 1);
  b.Reset();
  b.Put("a", "3");
  ApplyOK(m, b);
  BOOST_TEST(m.Get("a", &v, &kind));
  BOOST_TEST(kind == kKindPut);
  BOOST_TEST(v == "3");
}

BOOST_AUTO_TEST_CASE(invalid_payload) {
  MemTable m;
  std::string good;
  AppendEntry(&good, kKindPut, "a", "1");
  for (const std::string& p : {std::string("\x07"), std::string(), good + "\x07",
                               good.substr(0, good.size() - 1)}) {
    BOOST_TEST(m.Apply(p).Is(Code::kCorrupt));
  }
  BOOST_TEST(m.Count() == 0);
  BOOST_TEST(m.ApproxSize() == 0);
  std::string v;
  uint8_t kind;
  BOOST_TEST(!m.Get("a", &v, &kind));
}

BOOST_AUTO_TEST_CASE(iterator) {
  MemTable m;
  Batch b;
  for (int i = 0; i < 10; i++) {
    if (i == 5) {
      b.Delete(Fmt("k%02d", i));
    } else {
      b.Put(Fmt("k%02d", i), "v");
    }
  }
  ApplyOK(m, b);
  auto [keys, kinds] = Drain(m.NewIterator({}));
  BOOST_REQUIRE(keys.size() == 10u);
  for (int i = 0; i < 10; i++) {
    BOOST_TEST(keys[i] == Fmt("k%02d", i));
    BOOST_TEST(kinds[i] == (i == 5 ? kKindDelete : kKindPut));
  }
  auto k1 = Drain(m.NewIterator("k035")).first;
  BOOST_TEST(k1.size() == 6u);
  BOOST_TEST(k1.front() == "k04");
  auto k2 = Drain(m.NewIterator("k07")).first;
  BOOST_TEST(k2.size() == 3u);
  BOOST_TEST(k2.front() == "k07");
  BOOST_TEST(Drain(m.NewIterator("zzz")).first.empty());

  auto it = m.NewIterator({});
  BOOST_TEST(it->Close().ok());
  BOOST_TEST(it->Close().ok());
  BOOST_TEST(!it->Valid());
  BOOST_TEST(it->status().ok());
}

BOOST_AUTO_TEST_CASE(empty_iterator_and_collect) {
  MemTable m;
  BOOST_TEST(Drain(m.NewIterator({})).first.empty());
  std::vector<MemEntry> es;
  bool tr = true;
  std::string next;
  m.Collect({}, {}, 5, &es, &tr, &next);
  BOOST_TEST(es.empty());
  BOOST_TEST(!tr);
}

BOOST_AUTO_TEST_CASE(collect) {
  MemTable m;
  Batch b;
  for (int i = 0; i < 10; i++) b.Put(Fmt("k%02d", i), Fmt("v%02d", i));
  b.Delete("k03");
  ApplyOK(m, b);
  std::vector<MemEntry> es;
  bool tr;
  std::string nx;

  m.Collect({}, {}, 100, &es, &tr, &nx);
  BOOST_TEST(!tr);
  BOOST_REQUIRE(es.size() == 10u);
  BOOST_TEST(es[3].kind == kKindDelete);
  BOOST_TEST(es[3].value.empty());

  m.Collect("k03", "k07", 10, &es, &tr, &nx);
  BOOST_TEST((KeysOf(es) == Keys{"k03", "k04", "k05", "k06"}));
  BOOST_TEST(!tr);

  m.Collect({}, {}, 4, &es, &tr, &nx);
  BOOST_TEST((KeysOf(es) == Keys{"k00", "k01", "k02", "k03"}));
  BOOST_TEST(tr);
  BOOST_TEST(nx == "k04");

  m.Collect({}, {}, 10, &es, &tr, &nx);
  BOOST_TEST(es.size() == 10u);
  BOOST_TEST(!tr);

  m.Collect("k05", {}, 5, &es, &tr, &nx);
  BOOST_TEST((KeysOf(es) == Keys{"k05", "k06", "k07", "k08", "k09"}));
  BOOST_TEST(!tr);
  m.Collect("k05", {}, 4, &es, &tr, &nx);
  BOOST_TEST((KeysOf(es) == Keys{"k05", "k06", "k07", "k08"}));
  BOOST_TEST(tr);
  BOOST_TEST(nx == "k09");

  m.Collect("k03", "k06", 2, &es, &tr, &nx);
  BOOST_TEST((KeysOf(es) == Keys{"k03", "k04"}));
  BOOST_TEST(tr);
  BOOST_TEST(nx == "k05");

  m.Collect("zz", {}, 3, &es, &tr, &nx);
  BOOST_TEST(es.empty());
  BOOST_TEST(!tr);
}

BOOST_AUTO_TEST_CASE(random_sorted) {
  MemTable m;
  std::mt19937 rnd(42);
  std::map<std::string, std::string> want;
  for (int i = 0; i < 10000; i++) {
    std::string k = std::to_string(rnd() % 1000000000);
    std::string v = std::to_string(i);
    Batch b;
    b.Put(k, v);
    ApplyOK(m, b);
    want[k] = v;
  }
  BOOST_TEST(m.Count() == static_cast<int64_t>(want.size()));
  std::vector<MemEntry> es;
  bool tr;
  std::string nx;
  m.Collect({}, {}, want.size() + 1, &es, &tr, &nx);
  BOOST_TEST(!tr);
  BOOST_REQUIRE(es.size() == want.size());
  size_t i = 0;
  for (const auto& [k, v] : want) {
    BOOST_REQUIRE(es[i].key == k);
    BOOST_REQUIRE(es[i].value == v);
    i++;
  }
  auto keys = Drain(m.NewIterator({})).first;
  BOOST_TEST(keys.size() == want.size());
  BOOST_TEST(std::is_sorted(keys.begin(), keys.end()));
}

BOOST_AUTO_TEST_CASE(concurrent_readers_see_whole_batches) {
  MemTable m;
  const int batches = 2000;
  std::atomic<bool> stop{false};
  std::atomic<int> torn{0};
  std::thread writer([&] {
    for (int i = 1; i <= batches; i++) {
      std::string v = std::to_string(i);
      Batch b;
      b.Put("pA", v);
      b.Put("pB", v);
      b.Put(Fmt("c%05d", i % 500), v);
      if (!m.Apply(b.Data()).ok()) torn++;
    }
    stop = true;
  });
  std::vector<std::thread> readers;
  for (int r = 0; r < 4; r++) {
    readers.emplace_back([&] {
      while (!stop) {
        std::vector<MemEntry> es;
        bool tr;
        std::string nx;
        m.Collect("p", "q", 10, &es, &tr, &nx);
        if (es.size() == 2 && es[0].value != es[1].value) torn++;
        std::string v;
        uint8_t kind;
        (void)m.Get("c00001", &v, &kind);
        auto it = m.NewIterator({});
        for (; it->Valid(); it->Next()) {
          (void)it->key();
          (void)it->value();
        }
      }
    });
  }
  writer.join();
  for (auto& t : readers) t.join();
  BOOST_TEST(torn.load() == 0);
  std::string v;
  uint8_t kind;
  BOOST_TEST(m.Get("pA", &v, &kind));
  BOOST_TEST(v == std::to_string(batches));
}

BOOST_AUTO_TEST_SUITE_END()
