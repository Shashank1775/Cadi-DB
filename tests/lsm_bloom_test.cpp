#include <boost/test/unit_test.hpp>

#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "lsm/bloom.h"
#include "test_util.h"

using namespace lsm;
using testutil::Fmt;

namespace {

std::string Hex(const std::string& s) {
  std::string out;
  char buf[3];
  for (unsigned char c : s) {
    std::snprintf(buf, sizeof buf, "%02x", c);
    out += buf;
  }
  return out;
}

std::vector<uint64_t> HashesOf(const std::vector<std::string>& keys) {
  std::vector<uint64_t> out;
  for (const auto& k : keys) out.push_back(BloomHash(k));
  return out;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(bloom)

BOOST_AUTO_TEST_CASE(golden_hashes) {
  BOOST_TEST(BloomHash("") == 0xefd01f60ba992926ull);
  BOOST_TEST(BloomHash("a") == 0x82a2a958a9bece5bull);
  BOOST_TEST(BloomHash("hello") == 0xe9c562c0fdb23244ull);
  BOOST_TEST(BloomHash("key0000000000000001") == 0xb6006003a8cad199ull);
}

BOOST_AUTO_TEST_CASE(fnv_reference_values) {
  // Reference FNV-1a 64 values.
  BOOST_TEST(Fnv1a64("") == 14695981039346656037ull);
  BOOST_TEST(Fnv1a64("a") == 0xaf63dc4c8601ec8cull);
  BOOST_TEST(Fnv1a64("foobar") == 0x85944171f73967e8ull);
  std::string bin("\x00\xff binary", 9);
  BOOST_TEST(BloomHash(bin) == Fmix64(Fnv1a64(bin)));
}

BOOST_AUTO_TEST_CASE(golden_filters) {
  std::vector<std::string> k0to9;
  for (int i = 0; i < 10; i++) k0to9.push_back(Fmt("k%d", i));
  BOOST_TEST(Hex(BuildBloom(HashesOf({"a", "b", "c"}), 10)) == "45480d49090d490907");
  BOOST_TEST(Hex(BuildBloom(HashesOf(k0to9), 10)) == "d5d4f0f85c46772185685b456e07");
  BOOST_TEST(Hex(BuildBloom(HashesOf(k0to9), 3)) == "019778c00840854002");
}

BOOST_AUTO_TEST_CASE(k_values) {
  std::map<int, int> cases = {{10, 7}, {1, 1}, {100, 30}, {0, 1}, {-5, 1}, {3, 2}, {32, 22}};
  for (auto [bits, want] : cases) BOOST_TEST(BloomK(bits) == want, "bits " << bits);
}

BOOST_AUTO_TEST_CASE(no_false_negatives) {
  std::vector<uint64_t> hashes;
  for (int i = 0; i < 10000; i++) hashes.push_back(BloomHash(Fmt("key%d", i)));
  std::string filter = BuildBloom(hashes, 10);
  for (size_t i = 0; i < hashes.size(); i++) {
    BOOST_REQUIRE_MESSAGE(BloomMayContain(filter, hashes[i]), "false negative for key" << i);
  }
}

BOOST_AUTO_TEST_CASE(false_positive_rate) {
  const int n = 10000;
  std::vector<uint64_t> hashes;
  for (int i = 0; i < n; i++) hashes.push_back(BloomHash(Fmt("present%d", i)));
  std::string filter = BuildBloom(hashes, 10);
  int fp = 0;
  for (int i = 0; i < n; i++) {
    if (BloomMayContain(filter, BloomHash(Fmt("absent%d", i)))) fp++;
  }
  BOOST_TEST(fp < n * 3 / 100);
}

BOOST_AUTO_TEST_CASE(malformed_filter_says_maybe) {
  uint64_t h = BloomHash("x");
  BOOST_TEST(BloomMayContain("", h));
  BOOST_TEST(BloomMayContain(std::string(1, '\0'), h));
  BOOST_TEST(BloomMayContain(std::string("\0\0\0\0\x1f", 5), h));
  BOOST_TEST(BloomMayContain(std::string("\0\0\0\0\0", 5), h));
}

BOOST_AUTO_TEST_SUITE_END()
