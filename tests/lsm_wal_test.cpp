#include <boost/test/unit_test.hpp>

#include "lsm/coding.h"
#include "lsm/crc32c.h"
#include "lsm/file.h"
#include "lsm/wal.h"
#include "test_util.h"

using namespace lsm;
using testutil::Fmt;

namespace {

// Payload returns the i-th test batch payload (one or two entries).
std::string Payload(int i) {
  std::string p;
  AppendEntry(&p, kKindPut, Fmt("wal-key-%04d", i), std::string((i * 13) % 300, 'a' + i % 26));
  if (i % 3 == 0) AppendEntry(&p, kKindDelete, Fmt("wal-del-%04d", i), {});
  return p;
}

std::string WriteWal(const std::string& dir, uint64_t num, const std::vector<std::string>& ps) {
  std::unique_ptr<WalWriter> w;
  BOOST_REQUIRE(WalWriter::Create(dir, num, &w).ok());
  for (const auto& p : ps) BOOST_REQUIRE(w->AddRecord(p, nullptr).ok());
  BOOST_REQUIRE(w->Flush().ok());
  BOOST_REQUIRE(w->Sync().ok());
  BOOST_REQUIRE(w->Close().ok());
  return WalFileName(dir, num);
}

Status Replay(const std::string& path, std::vector<std::string>* got, int* n) {
  return ReplayWal(
      path,
      [&](std::string_view p) {
        got->emplace_back(p);
        return Status::OK();
      },
      n);
}

std::vector<std::string> Payloads(int n) {
  std::vector<std::string> v;
  for (int i = 0; i < n; i++) v.push_back(Payload(i));
  return v;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(wal)

BOOST_AUTO_TEST_CASE(round_trip) {
  testutil::TempDir dir;
  auto ps = Payloads(100);
  std::string path = WriteWal(dir.path(), 1, ps);
  std::vector<std::string> got;
  int n = 0;
  BOOST_REQUIRE(Replay(path, &got, &n).ok());
  BOOST_TEST(n == 100);
  BOOST_TEST((got == ps));
}

BOOST_AUTO_TEST_CASE(add_record_sizes) {
  testutil::TempDir dir;
  std::unique_ptr<WalWriter> w;
  BOOST_REQUIRE(WalWriter::Create(dir.path(), 2, &w).ok());
  std::string p = Payload(5);
  size_t n = 0;
  BOOST_REQUIRE(w->AddRecord(p, &n).ok());
  BOOST_TEST(n == 8 + p.size());
  BOOST_TEST(!w->AddRecord("", &n).ok());
  BOOST_REQUIRE(w->Close().ok());
  std::vector<std::string> got;
  int count = 0;
  BOOST_REQUIRE(Replay(WalFileName(dir.path(), 2), &got, &count).ok());
  BOOST_TEST(count == 1);
  BOOST_TEST(got[0] == p);
}

BOOST_AUTO_TEST_CASE(torn_tails) {
  auto ps = Payloads(100);
  const size_t last_len = ps[99].size();
  struct Case {
    const char* name;
    std::function<void(std::string&, size_t)> mutate;
  };
  std::vector<Case> cases = {
      {"truncate one byte", [](std::string& raw, size_t) { raw.pop_back(); }},
      {"five bytes of last header", [](std::string& raw, size_t last) { raw.resize(last + 5); }},
      {"payload byte flipped", [](std::string& raw, size_t) { raw.back() ^= '\xff'; }},
      {"last header len zero", [](std::string& raw, size_t last) { PutFixed32(&raw[last + 4], 0); }},
      {"last header len 0xFFFFFFFF",
       [](std::string& raw, size_t last) { PutFixed32(&raw[last + 4], 0xFFFFFFFFu); }},
  };
  for (const Case& c : cases) {
    BOOST_TEST_CONTEXT(c.name) {
      testutil::TempDir dir;
      std::string path = WriteWal(dir.path(), 1, ps);
      std::string raw = testutil::ReadFile(path);
      size_t last = raw.size() - (8 + last_len);
      c.mutate(raw, last);
      testutil::WriteFile(path, raw);
      std::vector<std::string> got;
      int n = 0;
      BOOST_TEST(Replay(path, &got, &n).ok());
      BOOST_TEST(n == 99);
    }
  }
}

BOOST_AUTO_TEST_CASE(bad_payload_tail) {
  testutil::TempDir dir;
  std::string path = WriteWal(dir.path(), 3, Payloads(99));
  // Append a record with a valid CRC whose payload does not decode.
  std::string bad = "\x07";
  char hdr[8];
  PutFixed32(hdr, Crc32c(bad));
  PutFixed32(hdr + 4, 1);
  testutil::WriteFile(path, testutil::ReadFile(path) + std::string(hdr, 8) + bad);
  std::vector<std::string> got;
  int n = 0;
  BOOST_TEST(Replay(path, &got, &n).ok());
  BOOST_TEST(n == 99);
}

BOOST_AUTO_TEST_CASE(callback_error_propagates) {
  testutil::TempDir dir;
  std::string path = WriteWal(dir.path(), 4, {Payload(1), Payload(2), Payload(3)});
  int n = 0;
  Status s = ReplayWal(
      path,
      [](std::string_view p) {
        if (p.find("wal-key-0002") != std::string_view::npos) return Status::IOError("boom");
        return Status::OK();
      },
      &n);
  BOOST_TEST(s.ToString() == "boom");
  BOOST_TEST(n == 1);
}

BOOST_AUTO_TEST_CASE(missing_file) {
  testutil::TempDir dir;
  int n;
  BOOST_TEST(!ReplayWal(dir.Sub("nope.log"), [](std::string_view) { return Status::OK(); }, &n).ok());
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(lock)

BOOST_AUTO_TEST_CASE(exclusive_and_release) {
  testutil::TempDir dir;
  std::unique_ptr<DirLock> l1, l2, l3;
  BOOST_REQUIRE(DirLock::Acquire(dir.path(), &l1).ok());
  BOOST_TEST(DirLock::Acquire(dir.path(), &l2).Is(Code::kLocked));
  l1.reset();
  BOOST_TEST(DirLock::Acquire(dir.path(), &l3).ok());
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(coding)

BOOST_AUTO_TEST_CASE(uvarint_round_trip_and_errors) {
  for (uint64_t v : {0ull, 1ull, 127ull, 128ull, 300ull, 1ull << 35, ~0ull}) {
    std::string b;
    AppendUvarint(&b, v);
    BOOST_TEST(static_cast<int>(b.size()) == UvarintLen(v));
    const char* p = b.data();
    uint64_t got = 0;
    BOOST_TEST(GetUvarint(&p, b.data() + b.size(), &got));
    BOOST_TEST(got == v);
    BOOST_TEST(p == b.data() + b.size());
    if (b.size() > 1) {
      const char* q = b.data();
      BOOST_TEST(!GetUvarint(&q, b.data() + b.size() - 1, &got));  // truncated
    }
  }
  std::string overflow(10, '\xff');
  overflow.back() = '\x02';
  const char* p = overflow.data();
  uint64_t v;
  BOOST_TEST(!GetUvarint(&p, overflow.data() + overflow.size(), &v));
}

BOOST_AUTO_TEST_CASE(crc32c_known_values) {
  BOOST_TEST(Crc32c("") == 0u);
  BOOST_TEST(Crc32c("123456789") == 0xE3069283u);
  BOOST_TEST(Crc32c(std::string(32, '\0')) == 0x8A9136AAu);
}

BOOST_AUTO_TEST_CASE(batch_validate) {
  Batch b;
  b.Put("a", "1");
  b.Delete("b");
  BOOST_TEST(b.Len() == 2);
  BOOST_TEST(b.Size() == EntryLen("a", "1") + EntryLen("b", ""));
  BOOST_TEST(b.Validate().ok());
  b.Put("", "x");
  BOOST_TEST(b.Validate().Is(Code::kEmptyKey));
  b.Reset();
  BOOST_TEST(b.Len() == 0);
  BOOST_TEST(b.Size() == 0u);
  SyncMode m;
  BOOST_TEST(ParseSyncMode(" Interval ", &m).ok());
  BOOST_TEST((m == SyncMode::kInterval));
  BOOST_TEST(ParseSyncMode("", &m).ok());
  BOOST_TEST((m == SyncMode::kAlways));
  Status bad = ParseSyncMode("sometimes", &m);
  BOOST_TEST(!bad.ok());
  BOOST_TEST(bad.ToString().find("sometimes") != std::string::npos);
  BOOST_TEST(SyncModeName(SyncMode::kNever) == "never");
}

BOOST_AUTO_TEST_SUITE_END()
