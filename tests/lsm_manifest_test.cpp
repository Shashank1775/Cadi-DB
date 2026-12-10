#include <boost/test/unit_test.hpp>

#include "lsm/file.h"
#include "lsm/manifest.h"
#include "test_util.h"

using namespace lsm;

BOOST_AUTO_TEST_SUITE(manifest)

BOOST_AUTO_TEST_CASE(missing_is_empty) {
  testutil::TempDir dir;
  Manifest m;
  bool found = true;
  BOOST_TEST(ReadManifest(dir.path(), &m, &found).ok());
  BOOST_TEST(!found);
}

BOOST_AUTO_TEST_CASE(round_trip) {
  testutil::TempDir dir;
  Manifest in;
  in.next_file_num = 42;
  in.tables = {{40, 40, 0}, {37, 31, 1}};
  BOOST_REQUIRE(WriteManifest(dir.path(), in).ok());
  Manifest out;
  bool found = false;
  BOOST_REQUIRE(ReadManifest(dir.path(), &out, &found).ok());
  BOOST_TEST(found);
  BOOST_TEST(out.version == 1);
  BOOST_TEST(out.next_file_num == 42u);
  BOOST_REQUIRE(out.tables.size() == 2u);
  BOOST_TEST((out.tables[0] == in.tables[0]));
  BOOST_TEST((out.tables[1] == in.tables[1]));
}

BOOST_AUTO_TEST_CASE(exact_bytes) {
  testutil::TempDir dir;
  Manifest m;
  m.next_file_num = 42;
  m.tables = {{40, 40, 0}, {37, 31, 1}};
  BOOST_REQUIRE(WriteManifest(dir.path(), m).ok());
  BOOST_TEST(testutil::ReadFile(dir.Sub("MANIFEST")) ==
             R"({"version":1,"next_file_num":42,"tables":[{"num":40,"seq":40,"tier":0},{"num":37,"seq":31,"tier":1}]})");
}

BOOST_AUTO_TEST_CASE(empty_tables) {
  testutil::TempDir dir;
  Manifest m;
  m.next_file_num = 5;
  BOOST_REQUIRE(WriteManifest(dir.path(), m).ok());
  BOOST_TEST(testutil::ReadFile(dir.Sub("MANIFEST")) ==
             R"({"version":1,"next_file_num":5,"tables":[]})");
  Manifest out;
  bool found = false;
  BOOST_REQUIRE(ReadManifest(dir.path(), &out, &found).ok());
  BOOST_TEST(found);
  BOOST_TEST(out.tables.empty());
}

BOOST_AUTO_TEST_CASE(no_temp_left_behind) {
  testutil::TempDir dir;
  for (int i = 0; i < 3; i++) {
    Manifest m;
    m.next_file_num = i + 1;
    BOOST_REQUIRE(WriteManifest(dir.path(), m).ok());
  }
  BOOST_TEST(!FileExists(dir.Sub("MANIFEST.tmp")));
}

BOOST_AUTO_TEST_CASE(invalid_json) {
  testutil::TempDir dir;
  testutil::WriteFile(dir.Sub("MANIFEST"), "{bad");
  Manifest m;
  bool found;
  BOOST_TEST(ReadManifest(dir.path(), &m, &found).Is(Code::kCorrupt));
}

BOOST_AUTO_TEST_CASE(unsupported_version) {
  testutil::TempDir dir;
  testutil::WriteFile(dir.Sub("MANIFEST"), R"({"version":2,"next_file_num":1,"tables":[]})");
  Manifest m;
  bool found;
  BOOST_TEST(ReadManifest(dir.path(), &m, &found).Is(Code::kCorrupt));
}

BOOST_AUTO_TEST_CASE(null_tables_and_unknown_fields) {
  testutil::TempDir dir;
  testutil::WriteFile(dir.Sub("MANIFEST"), R"({"version":1,"next_file_num":3,"tables":null,"x":1})");
  Manifest m;
  bool found = false;
  BOOST_REQUIRE(ReadManifest(dir.path(), &m, &found).ok());
  BOOST_TEST(found);
  BOOST_TEST(m.next_file_num == 3u);
  BOOST_TEST(m.tables.empty());
}

BOOST_AUTO_TEST_SUITE_END()
