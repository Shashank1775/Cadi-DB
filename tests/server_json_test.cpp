#include <boost/test/unit_test.hpp>

#include "server/handler.h"
#include <cstdio>

#include "server/json.h"
#include "server/util.h"

using namespace cadicont;
using namespace std::chrono_literals;

BOOST_AUTO_TEST_SUITE(json_writer)

BOOST_AUTO_TEST_CASE(go_string_escaping) {
  std::string out;
  AppendJsonString(&out, "a\"\\\n\r\t\b\f\x01\x1f\x7f<>&\xe2\x80\xa8\xe2\x80\xa9\xff\xe2\x9c\x93");
  BOOST_TEST(out == "\"a\\\"\\\\\\n\\r\\t\\b\\f\\u0001\\u001f\x7f\\u003c\\u003e\\u0026\\u2028\\u2029\\ufffd\xe2\x9c\x93\"");
  out.clear();
  AppendJsonString(&out, std::string("\0", 1));
  BOOST_TEST(out == "\"\\u0000\"");
  out.clear();
  AppendJsonString(&out, "\xed\xa0\x80");  // an encoded surrogate is invalid UTF-8
  BOOST_TEST(out == "\"\\ufffd\\ufffd\\ufffd\"");
  out.clear();
  AppendJsonString(&out, "\xc0\xaf");  // overlong
  BOOST_TEST(out == "\"\\ufffd\\ufffd\"");
}

BOOST_AUTO_TEST_CASE(compact_and_indent) {
  JsonWriter c;
  c.BeginObject().Key("a").Int(1).Key("b").BeginArray().EndArray().Key("c").BeginObject().EndObject();
  c.Key("d").BeginArray().Uint(1).Bool(false).Null().EndArray().EndObject();
  BOOST_TEST(c.str() == R"({"a":1,"b":[],"c":{},"d":[1,false,null]})");
  JsonWriter in(true);
  in.BeginObject().Key("a").Int(1).Key("b").BeginArray().EndArray().Key("d").BeginArray().Uint(1).String("x").EndArray();
  in.Key("o").BeginObject().Key("k").Double(1.5).EndObject().EndObject();
  BOOST_TEST(in.str() == "{\n  \"a\": 1,\n  \"b\": [],\n  \"d\": [\n    1,\n    \"x\"\n  ],\n  \"o\": {\n    \"k\": 1.5\n  }\n}");
}

BOOST_AUTO_TEST_CASE(doubles_like_go) {
  BOOST_TEST(FormatJsonDouble(0) == "0");
  BOOST_TEST(FormatJsonDouble(1) == "1");
  BOOST_TEST(FormatJsonDouble(-2.5) == "-2.5");
  BOOST_TEST(FormatJsonDouble(0.1) == "0.1");
  BOOST_TEST(FormatJsonDouble(123456.789) == "123456.789");
  BOOST_TEST(FormatJsonDouble(1e20) == "100000000000000000000");
  BOOST_TEST(FormatJsonDouble(1e21) == "1e+21");
  BOOST_TEST(FormatJsonDouble(1e-6) == "0.000001");
  BOOST_TEST(FormatJsonDouble(1e-7) == "1e-7");
  BOOST_TEST(FormatJsonDouble(433012.3456) == "433012.3456");
}

BOOST_AUTO_TEST_CASE(stats_json_order) {
  lsm::Stats s;
  s.sync_mode = "always";
  std::string j = StatsJson(s);
  BOOST_TEST(j.rfind(R"({"memtable_bytes":0,"memtable_entries":0,"immutable_memtables":0,"tables":0,"tables_per_tier":[],)", 0) == 0);
  BOOST_TEST(j.find(R"("sync_mode":"always","auto_compaction":false,"gets":0)") != std::string::npos);
  const std::string tail = R"(,"table_block_reads":0})";
  BOOST_TEST(j.substr(j.size() - tail.size()) == tail);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(respond)

BOOST_AUTO_TEST_CASE(error_status) {
  struct Case {
    lsm::Status s;
    int status;
    std::string msg;
  };
  std::vector<Case> cases = {
      {lsm::Status::NotFound(), 404, "not found"},
      {lsm::Status::EmptyKey(), 400, "empty key"},
      {lsm::Status::KeyTooLarge(), 400, "key too large"},
      {lsm::Status::ValueTooLarge(), 413, "value too large"},
      {lsm::Status::BatchTooLarge(), 413, "batch too large"},
      {lsm::Status::Closed(), 503, "database closed"},
      {lsm::Status::IOError("boom"), 500, "internal error: boom"},
      {lsm::Status::IOError("boom").WithContext("x"), 500, "internal error: x: boom"},
      {lsm::Status::Closed().WithContext("x"), 503, "database closed"},
  };
  for (const auto& c : cases) {
    Response r = StatusResponse(c.s);
    BOOST_TEST(r.status == c.status);
    BOOST_TEST(r.Header("Content-Type") == "application/json");
    std::string want;
    AppendJsonString(&want, c.msg);
    BOOST_TEST(r.body == "{\"error\":" + want + "}");
  }
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(util)

BOOST_AUTO_TEST_CASE(base64) {
  BOOST_TEST(Base64Encode("") == "");
  BOOST_TEST(Base64Encode("\xff") == "/w==");
  BOOST_TEST(Base64Encode("ab") == "YWI=");
  BOOST_TEST(Base64Encode("abc") == "YWJj");
  std::string bin("\0\x01\x02\xfe\xff/+=", 8);
  std::string out, err;
  BOOST_TEST(Base64Decode(Base64Encode(bin), &out, &err));
  BOOST_TEST(out == bin);
  BOOST_TEST(Base64Decode("", &out, &err));
  BOOST_TEST(out.empty());
  BOOST_TEST(Base64Decode("YW\r\nJj", &out, &err));
  BOOST_TEST(out == "abc");
  BOOST_TEST(!Base64Decode("!!!", &out, &err));
  BOOST_TEST(err == "illegal base64 data at input byte 0");
  BOOST_TEST(!Base64Decode("/w", &out, &err));
  BOOST_TEST(!Base64Decode("YWJj=", &out, &err));
  BOOST_TEST(!Base64Decode("YQ==YQ==", &out, &err));
  BOOST_TEST(!Base64Decode("Y===", &out, &err));
}

BOOST_AUTO_TEST_CASE(query_parsing) {
  Query q("a=1&a=2&b=x+y&c=%41&bad=%zz&semi=1;2&d&e=");
  BOOST_TEST(q.Get("a") == "1");
  BOOST_TEST(q.Get("b") == "x y");
  BOOST_TEST(q.Get("c") == "A");
  BOOST_TEST(!q.Has("bad"));
  BOOST_TEST(!q.Has("semi"));
  BOOST_TEST(q.Has("d"));
  BOOST_TEST(q.Get("d") == "");
  BOOST_TEST(q.Has("e"));
  BOOST_TEST(!q.Has("zzz"));
  std::string p;
  BOOST_TEST(PathUnescape("/a+b%2F%e2%9c%93", &p));
  BOOST_TEST(p == "/a+b/\xe2\x9c\x93");
  BOOST_TEST(!PathUnescape("/a%2", &p));
  BOOST_TEST(!PathUnescape("/a%g0", &p));
}

BOOST_AUTO_TEST_CASE(sha256) {
  auto hex = [](const std::array<uint8_t, 32>& d) {
    std::string s;
    char b[3];
    for (uint8_t c : d) {
      snprintf(b, sizeof b, "%02x", c);
      s += b;
    }
    return s;
  };
  BOOST_TEST(hex(Sha256("")) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  BOOST_TEST(hex(Sha256("abc")) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  BOOST_TEST(hex(Sha256(std::string(1000, 'a'))) ==
             "41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3");
}

BOOST_AUTO_TEST_CASE(durations) {
  BOOST_TEST(FormatDuration(0ns) == "0s");
  BOOST_TEST(FormatDuration(999ns) == "999ns");
  BOOST_TEST(FormatDuration(1500ns) == "1.5\xc2\xb5s");
  BOOST_TEST(FormatDuration(1500000ns) == "1.5ms");
  BOOST_TEST(FormatDuration(1s) == "1s");
  BOOST_TEST(FormatDuration(100ms) == "100ms");
  BOOST_TEST(FormatDuration(90s) == "1m30s");
  BOOST_TEST(FormatDuration(3723500ms) == "1h2m3.5s");
  BOOST_TEST(FormatDuration(-2s) == "-2s");
  std::chrono::nanoseconds d;
  std::string err;
  BOOST_TEST(ParseDuration("100ms", &d, &err));
  BOOST_TEST(d.count() == 100000000);
  BOOST_TEST(ParseDuration("1h30m", &d, &err));
  BOOST_TEST(d == std::chrono::nanoseconds(5400s));
  BOOST_TEST(ParseDuration("1.5s", &d, &err));
  BOOST_TEST(d == std::chrono::nanoseconds(1500ms));
  BOOST_TEST(ParseDuration("0", &d, &err));
  BOOST_TEST(d.count() == 0);
  BOOST_TEST(ParseDuration("-5us", &d, &err));
  BOOST_TEST(d.count() == -5000);
  BOOST_TEST(!ParseDuration("", &d, &err));
  BOOST_TEST(!ParseDuration("10", &d, &err));
  BOOST_TEST(!ParseDuration("5x", &d, &err));
  BOOST_TEST(!ParseDuration("abc", &d, &err));
}

BOOST_AUTO_TEST_SUITE_END()
