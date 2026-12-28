#include <boost/test/unit_test.hpp>

#include <filesystem>
#include <mutex>

#include "server/json.h"
#include "server/util.h"
#include "server_test_util.h"

using namespace stest;
using cadicont::Base64Decode;
using cadicont::Base64Encode;
using cadicont::Config;
namespace json = boost::json;

namespace {

HttpResponse PostMGet(Server& srv, const std::string& body) { return srv.Do("POST", "/v1/mget", body); }
HttpResponse PostBatch(Server& srv, const std::string& body) { return srv.Do("POST", "/v1/batch", body); }
HttpResponse PostPurge(Server& srv, const std::string& body) { return srv.Do("POST", "/v1/purge", body); }

std::string Quote(const std::string& s) {
  std::string out;
  cadicont::AppendJsonString(&out, s);
  return out;
}

// ScanPage is a decoded GET /v1/scan response.
struct ScanPage {
  std::vector<std::string> keys;
  std::vector<std::optional<std::string>> values;
  std::optional<std::string> next;
};

ScanPage DecodePage(const std::string& body) {
  ScanPage p;
  auto o = json::parse(body).as_object();
  for (const auto& it : o.at("items").as_array()) {
    const auto& io = it.as_object();
    p.keys.emplace_back(io.at("key").as_string());
    if (io.contains("value")) {
      p.values.emplace_back(std::string(io.at("value").as_string()));
    } else {
      p.values.emplace_back();
    }
  }
  if (!o.at("next").is_null()) p.next = std::string(o.at("next").as_string());
  return p;
}

std::string UrlEncode(const std::string& s) {
  static const char* hex = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(hex[c >> 4]);
      out.push_back(hex[c & 15]);
    }
  }
  return out;
}

// PageAll follows next links of /v1/scan with the given extra query.
std::vector<std::string> PageAll(Server& srv, const std::string& query, bool base64 = false) {
  std::vector<std::string> keys;
  std::string start;
  for (int i = 0; i < 10000; i++) {
    std::string target = "/v1/scan?" + query;
    if (!start.empty()) target += "&start=" + UrlEncode(start);
    auto r = srv.Do("GET", target);
    BOOST_REQUIRE_MESSAGE(r.status == 200, r.body);
    ScanPage p = DecodePage(r.body);
    for (auto& k : p.keys) keys.push_back(k);
    if (!p.next) return keys;
    start = *p.next;
  }
  BOOST_FAIL("pagination did not terminate");
  return keys;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(mget)

BOOST_AUTO_TEST_CASE(basic) {
  Server srv;
  srv.store().MustPut("a", "1");
  srv.store().MustPut("b", "2");
  srv.store().MustPut("e", "");
  auto r = PostMGet(srv, R"({"keys":["a","missing","b","e"]})");
  BOOST_TEST(r.status == 200);
  BOOST_TEST(r.Header("Content-Type") == "application/json");
  BOOST_TEST(r.body == R"({"values":["1",null,"2",""]})");
}

BOOST_AUTO_TEST_CASE(empty_keys_and_explicit_utf8) {
  Server srv;
  auto r = PostMGet(srv, R"({"keys":[]})");
  BOOST_TEST(r.status == 200);
  BOOST_TEST(r.body == R"({"values":[]})");
  srv.store().MustPut("a", "1");
  r = PostMGet(srv, R"({"keys":["a"],"encoding":"utf8"})");
  BOOST_TEST(r.body == R"({"values":["1"]})");
  // Field names match case-insensitively.
  r = PostMGet(srv, R"({"KEYS":["a"]})");
  BOOST_TEST(r.body == R"({"values":["1"]})");
  // A top-level null is an empty request.
  ExpectError(PostMGet(srv, "null"), 400, "invalid parameter: keys");
}

BOOST_AUTO_TEST_CASE(base64) {
  Server srv;
  std::string key("\0\xff/", 3), val("\x01\x02\x03\x00", 4);
  BOOST_REQUIRE(srv.store().db->Put(key, val).ok());
  auto r = PostMGet(srv, "{\"keys\":[" + Quote(Base64Encode(key)) + "," + Quote(Base64Encode("nope")) +
                             "],\"encoding\":\"base64\"}");
  BOOST_TEST(r.status == 200);
  auto vals = json::parse(r.body).as_object().at("values").as_array();
  BOOST_REQUIRE(vals.size() == 2u);
  BOOST_REQUIRE(vals[0].is_string());
  BOOST_TEST(vals[1].is_null());
  std::string dec, err;
  BOOST_TEST(Base64Decode(std::string(vals[0].as_string()), &dec, &err));
  BOOST_TEST(dec == val);
}

BOOST_AUTO_TEST_CASE(invalid_encoding_and_base64) {
  Server srv;
  ExpectError(PostMGet(srv, R"({"keys":["a"],"encoding":"hex"})"), 400, "invalid encoding");
  auto r = PostMGet(srv, R"({"keys":["!!!"],"encoding":"base64"})");
  BOOST_TEST(r.status == 400);
  BOOST_TEST(StartsWith(ErrorMessage(r.body), "invalid base64: "));
}

BOOST_AUTO_TEST_CASE(keys_parameter) {
  Server srv;
  for (const char* body : {"{}", R"({"keys":null})"}) {
    ExpectError(PostMGet(srv, body), 400, "invalid parameter: keys");
  }
  for (const char* body : {R"({"keys":"a"})", R"({"keys":[1]})", R"({"encoding":5,"keys":[]})", "[1]", "5"}) {
    auto r = PostMGet(srv, body);
    BOOST_TEST(r.status == 400, body);
    BOOST_TEST(StartsWith(ErrorMessage(r.body), "invalid json: "), body);
  }
}

BOOST_AUTO_TEST_CASE(key_count_limit) {
  Server srv;
  auto body = [](size_t n) {
    std::string b = "{\"keys\":[";
    for (size_t i = 0; i < n; i++) b += i ? ",\"k\"" : "\"k\"";
    return b + "]}";
  };
  ExpectError(PostMGet(srv, body(cadicont::kMaxMGetKeys + 1)), 400, "invalid parameter: keys");
  auto r = PostMGet(srv, body(cadicont::kMaxMGetKeys));
  BOOST_TEST(r.status == 200);
  BOOST_TEST(json::parse(r.body).as_object().at("values").as_array().size() == cadicont::kMaxMGetKeys);
}

BOOST_AUTO_TEST_CASE(empty_and_oversized_key) {
  Server srv;
  ExpectError(PostMGet(srv, R"({"keys":[""]})"), 400, "empty key");
  ExpectError(PostMGet(srv, R"({"keys":[null]})"), 400, "empty key");
  ExpectError(PostMGet(srv, "{\"keys\":[\"" + std::string(lsm::kMaxKeySize + 1, 'a') + "\"]}"), 400,
              "key too large");
}

BOOST_AUTO_TEST_CASE(bad_json) {
  Server srv;
  ExpectError(PostMGet(srv, "   "), 400, "invalid json: empty body");
  ExpectError(srv.Do("POST", "/v1/mget"), 400, "invalid json: empty body");
  for (const char* body : {"{", R"({"keys":["a"]} x)", R"({"keys":['a']})"}) {
    auto r = PostMGet(srv, body);
    BOOST_TEST(r.status == 400);
    BOOST_TEST(StartsWith(ErrorMessage(r.body), "invalid json: "));
  }
}

BOOST_AUTO_TEST_CASE(unknown_field_ignored) {
  Server srv;
  BOOST_TEST(PostMGet(srv, R"({"keys":["a"],"x":1})").status == 200);
}

BOOST_AUTO_TEST_CASE(invalid_utf8_values) {
  Server srv;
  srv.store().MustPut("bad", "a\xff<b>&\xe2\x80\xa8");
  auto r = PostMGet(srv, R"({"keys":["bad"]})");
  BOOST_TEST(r.body == "{\"values\":[\"a\\ufffd\\u003cb\\u003e\\u0026\\u2028\"]}");
  // Invalid UTF-8 inside a request string becomes U+FFFD.
  srv.store().MustPut("x\xef\xbf\xbd", "repl");
  r = PostMGet(srv, "{\"keys\":[\"x\xff\"]}");
  BOOST_TEST(r.body == R"({"values":["repl"]})");
}

BOOST_AUTO_TEST_CASE(store_errors) {
  Server srv;
  srv.store().MustPut("a", "1");
  srv.store().SetErr(lsm::Status::Closed());
  ExpectError(PostMGet(srv, R"({"keys":["a"]})"), 503, "database closed");
  srv.store().SetErr(lsm::Status::IOError("boom"));
  ExpectError(PostMGet(srv, R"({"keys":["a"]})"), 500, "internal error: boom");
}

BOOST_AUTO_TEST_CASE(body_too_large) {
  Config c;
  c.max_body_bytes = 32;
  Server srv(c);
  ExpectError(PostMGet(srv, R"({"keys":[")" + std::string(100, 'a') + R"("]})"), 413,
              "request body too large");
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(batch)

BOOST_AUTO_TEST_CASE(mixed_ops) {
  Server srv;
  srv.store().MustPut("k2", "old");
  auto r = PostBatch(srv, R"({"ops":[{"op":"put","key":"k","value":"v"},{"op":"delete","key":"k2"}]})");
  BOOST_TEST(r.status == 200);
  BOOST_TEST(r.body == R"({"applied":2})");
  BOOST_TEST(r.Header("Content-Type") == "application/json");
  BOOST_TEST(srv.store().MustGet("k") == "v");
  BOOST_TEST(srv.store().Missing("k2"));
}

BOOST_AUTO_TEST_CASE(later_op_wins_and_empty_value) {
  Server srv;
  auto r = PostBatch(srv, R"({"ops":[{"op":"put","key":"x","value":"1"},{"op":"delete","key":"x"},{"op":"put","key":"y","value":"1"},{"op":"put","key":"y","value":"2"}]})");
  BOOST_TEST(r.status == 200);
  BOOST_TEST(srv.store().Missing("x"));
  BOOST_TEST(srv.store().MustGet("y") == "2");
  BOOST_TEST(PostBatch(srv, R"({"ops":[{"op":"put","key":"e","value":""}]})").status == 200);
  BOOST_TEST(srv.store().MustGet("e").empty());
  r = PostBatch(srv, R"({"ops":[]})");
  BOOST_TEST(r.status == 200);
  BOOST_TEST(r.body == R"({"applied":0})");
}

BOOST_AUTO_TEST_CASE(ops_parameter) {
  Server srv;
  ExpectError(PostBatch(srv, "{}"), 400, "invalid parameter: ops");
  ExpectError(PostBatch(srv, R"({"ops":null})"), 400, "invalid parameter: ops");
  std::string big = "{\"ops\":[";
  for (size_t i = 0; i <= cadicont::kMaxBatchOps; i++) big += i ? R"(,{"op":"delete","key":"k"})" : R"({"op":"delete","key":"k"})";
  big += "]}";
  ExpectError(PostBatch(srv, big), 400, "invalid parameter: ops");
}

BOOST_AUTO_TEST_CASE(invalid_op) {
  Server srv;
  for (const char* body : {R"({"ops":[{"op":"upsert","key":"a","value":"1"}]})",
                           R"({"ops":[{"key":"a","value":"1"}]})",
                           R"({"ops":[{"op":"PUT","key":"a","value":"1"}]})", R"({"ops":[null]})"}) {
    ExpectError(PostBatch(srv, body), 400, "invalid parameter: op");
  }
}

BOOST_AUTO_TEST_CASE(invalid_value) {
  Server srv;
  for (const char* body : {R"({"ops":[{"op":"put","key":"a"}]})",
                           R"({"ops":[{"op":"put","key":"a","value":null}]})",
                           R"({"ops":[{"op":"put","key":"a","value":5}]})",
                           R"({"ops":[{"op":"put","key":"a","value":{"x":1}}]})",
                           R"({"ops":[{"op":"put","key":"a","value":true}]})"}) {
    ExpectError(PostBatch(srv, body), 400, "invalid parameter: value");
  }
}

BOOST_AUTO_TEST_CASE(delete_ignores_value) {
  Server srv;
  srv.store().MustPut("d", "x");
  BOOST_TEST(PostBatch(srv, R"({"ops":[{"op":"delete","key":"d","value":5}]})").status == 200);
  BOOST_TEST(srv.store().Missing("d"));
}

BOOST_AUTO_TEST_CASE(atomicity) {
  Server srv;
  ExpectError(PostBatch(srv, R"({"ops":[{"op":"put","key":"a","value":"1"},{"op":"put","key":"","value":"x"}]})"),
              400, "empty key");
  BOOST_TEST(srv.store().Missing("a"));
  ExpectError(PostBatch(srv, R"({"ops":[{"op":"put","key":"a","value":"1"},{"op":"bad"}]})"), 400,
              "invalid parameter: op");
  BOOST_TEST(srv.store().Missing("a"));
  BOOST_TEST(srv.store().writes() == 1);  // only the empty-key batch reached Write
}

BOOST_AUTO_TEST_CASE(base64_round_trip) {
  Server srv;
  std::string key("\0\xff+/", 4), val("\x01\x00\xfex", 4);
  auto r = PostBatch(srv, "{\"encoding\":\"base64\",\"ops\":[{\"op\":\"put\",\"key\":" + Quote(Base64Encode(key)) +
                              ",\"value\":" + Quote(Base64Encode(val)) + "}]}");
  BOOST_TEST(r.status == 200);
  BOOST_TEST(r.body == R"({"applied":1})");
  BOOST_TEST(srv.store().MustGet(key) == val);
  r = PostBatch(srv, R"({"encoding":"base64","ops":[{"op":"put","key":"YQ==","value":"!!!"}]})");
  BOOST_TEST(r.status == 400);
  BOOST_TEST(StartsWith(ErrorMessage(r.body), "invalid base64: "));
  ExpectError(PostBatch(srv, R"({"encoding":"nope","ops":[]})"), 400, "invalid encoding");
}

BOOST_AUTO_TEST_CASE(key_too_large) {
  Server srv;
  ExpectError(PostBatch(srv, "{\"ops\":[{\"op\":\"put\",\"key\":\"" + std::string(lsm::kMaxKeySize + 1, 'k') +
                                 "\",\"value\":\"v\"}]}"),
              400, "key too large");
}

BOOST_AUTO_TEST_CASE(store_errors) {
  Server srv;
  const std::string req = R"({"ops":[{"op":"put","key":"a","value":"1"}]})";
  srv.store().SetErr(lsm::Status::BatchTooLarge());
  ExpectError(PostBatch(srv, req), 413, "batch too large");
  srv.store().SetErr(lsm::Status::ValueTooLarge().WithContext("w"));
  ExpectError(PostBatch(srv, req), 413, "value too large");
  srv.store().SetErr(lsm::Status::Closed());
  ExpectError(PostBatch(srv, req), 503, "database closed");
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(scan)

BOOST_AUTO_TEST_CASE(empty_db_and_exact_body) {
  Server srv;
  auto r = srv.Do("GET", "/v1/scan");
  BOOST_TEST(r.status == 200);
  BOOST_TEST(r.body == R"({"items":[],"next":null})");
  srv.store().MustPut("a", "1");
  srv.store().MustPut("b", "2");
  r = srv.Do("GET", "/v1/scan");
  BOOST_TEST(r.body == R"({"items":[{"key":"a","value":"1"},{"key":"b","value":"2"}],"next":null})");
}

BOOST_AUTO_TEST_CASE(order_deletes_and_ranges) {
  Server srv;
  for (const char* k : {"b3", "a1", "b1", "a3", "a2", "b2", "a4", "a5", "c1"}) srv.store().MustPut(k, "v");
  BOOST_REQUIRE(srv.store().db->Delete("a3").ok());
  BOOST_REQUIRE(srv.store().db->Delete("c1").ok());
  BOOST_TEST((PageAll(srv, "") == std::vector<std::string>{"a1", "a2", "a4", "a5", "b1", "b2", "b3"}));
  BOOST_TEST((PageAll(srv, "prefix=b") == std::vector<std::string>{"b1", "b2", "b3"}));
  BOOST_TEST((PageAll(srv, "start=a4&end=b2") == std::vector<std::string>{"a4", "a5", "b1"}));
}

BOOST_AUTO_TEST_CASE(keys_only) {
  Server srv;
  srv.store().MustPut("a", "1");
  for (const char* q : {"keys_only=true", "keys_only=1"}) {
    auto r = srv.Do("GET", std::string("/v1/scan?") + q);
    BOOST_TEST(r.body == R"({"items":[{"key":"a"}],"next":null})");
  }
  for (const char* q : {"keys_only=false", "keys_only=0", "keys_only="}) {
    auto r = srv.Do("GET", std::string("/v1/scan?") + q);
    BOOST_TEST(r.body == R"({"items":[{"key":"a","value":"1"}],"next":null})");
  }
  ExpectError(srv.Do("GET", "/v1/scan?keys_only=yes"), 400, "invalid parameter: keys_only");
}

BOOST_AUTO_TEST_CASE(pagination) {
  Server srv;
  std::vector<std::string> all;
  for (int i = 0; i < 9; i++) {
    std::string k = testutil::Fmt("p%02d", i);
    srv.store().MustPut(k, "v");
    all.push_back(k);
  }
  srv.store().MustPut("q1", "v");
  auto r = srv.Do("GET", "/v1/scan?limit=2");
  ScanPage p = DecodePage(r.body);
  BOOST_TEST(p.keys.size() == 2u);
  BOOST_TEST((p.next && *p.next == "p02"));
  BOOST_TEST((PageAll(srv, "limit=2&prefix=p") == all));
  all.push_back("q1");
  BOOST_TEST((PageAll(srv, "limit=3") == all));
}

BOOST_AUTO_TEST_CASE(invalid_limit_and_clamp) {
  Server srv;
  for (const char* q : {"limit=0", "limit=-1", "limit=+5", "limit=abc", "limit=", "limit=1.5", "limit=-99999999999999999999"}) {
    ExpectError(srv.Do("GET", std::string("/v1/scan?") + q), 400, "invalid parameter: limit");
  }
  lsm::Batch b;
  for (int i = 0; i < 10050; i++) b.Put(testutil::Fmt("k%06d", i), "v");
  BOOST_REQUIRE(srv.store().db->Write(b).ok());
  for (const char* q : {"limit=20000", "limit=99999999999999999999999", "limit=%2B20000"}) {
    BOOST_TEST(DecodePage(srv.Do("GET", std::string("/v1/scan?") + q).body).keys.size() == 10000u);
  }
  BOOST_TEST(DecodePage(srv.Do("GET", "/v1/scan").body).keys.size() == 100u);
}

BOOST_AUTO_TEST_CASE(empty_value_appears) {
  Server srv;
  srv.store().MustPut("e", "");
  BOOST_TEST(srv.Do("GET", "/v1/scan").body == R"({"items":[{"key":"e","value":""}],"next":null})");
}

BOOST_AUTO_TEST_CASE(base64) {
  Server srv;
  std::vector<std::string> want;
  for (int i = 0; i < 5; i++) {
    std::string k = std::string("\xff\x00", 2) + static_cast<char>(i);
    srv.store().MustPut(k, std::string(1, static_cast<char>(i)));
    want.push_back(k);
  }
  std::vector<std::string> got;
  for (const auto& k64 : PageAll(srv, "encoding=base64&limit=2&prefix=" + UrlEncode(Base64Encode("\xff")))) {
    std::string k, err;
    BOOST_REQUIRE(Base64Decode(k64, &k, &err));
    got.push_back(k);
  }
  BOOST_TEST((got == want));
  auto r = srv.Do("GET", "/v1/scan?encoding=base64&start=!!!");
  BOOST_TEST(r.status == 400);
  BOOST_TEST(StartsWith(ErrorMessage(r.body), "invalid base64: "));
  ExpectError(srv.Do("GET", "/v1/scan?encoding=hex"), 400, "invalid encoding");
}

BOOST_AUTO_TEST_CASE(store_closed) {
  Server srv;
  srv.store().SetErr(lsm::Status::Closed());
  ExpectError(srv.Do("GET", "/v1/scan"), 503, "database closed");
}

BOOST_AUTO_TEST_SUITE_END()

namespace {

// RecordingStore answers Purge with a canned receipt and remembers the keys it was given.
// Everything else is unused by these tests.
class RecordingStore : public cadicont::Store {
 public:
  lsm::Status Purge(const std::vector<std::string>& keys, lsm::PurgeReceipt* receipt) override {
    calls++;
    last_keys = keys;
    *receipt = canned;
    return result;
  }
  lsm::Status Get(std::string_view, std::string*) override { return lsm::Status::NotFound(); }
  lsm::Status Put(std::string_view, std::string_view) override { return lsm::Status::OK(); }
  lsm::Status Delete(std::string_view) override { return lsm::Status::OK(); }
  lsm::Status Write(const lsm::Batch&) override { return lsm::Status::OK(); }
  lsm::Status Scan(const lsm::ScanOptions&, lsm::ScanResult*) override { return lsm::Status::OK(); }
  lsm::Status Flush() override { return lsm::Status::OK(); }
  lsm::Status Compact() override { return lsm::Status::OK(); }
  void SetBloomEnabled(bool) override {}
  bool BloomEnabled() const override { return true; }
  lsm::Stats GetStats() const override { return {}; }

  int calls = 0;
  std::vector<std::string> last_keys;
  lsm::PurgeReceipt canned;
  lsm::Status result;
};

}  // namespace

BOOST_AUTO_TEST_SUITE(purge)

BOOST_AUTO_TEST_CASE(receipt_json) {
  RecordingStore st;
  st.canned.keys = 2;
  st.canned.versions_removed = 5;
  st.canned.tables_checked = 4;
  st.canned.tables_ruled_out = 2;
  st.canned.rewritten = {{7, 12, 1, 1000, 900}, {9, 0, 0, 300, 0}};
  st.canned.files_removed = {"000007.sst", "000009.sst", "000003.log"};
  st.canned.bytes_read = 1300;
  st.canned.bytes_written = 900;
  st.canned.live_bytes = 5000;
  st.canned.elapsed = std::chrono::microseconds(1234);
  Server srv({}, &st);
  auto r = PostPurge(srv, R"({"keys":["user/1","user/2"]})");
  BOOST_TEST(r.status == 200);
  BOOST_TEST(r.Header("Content-Type") == "application/json");
  BOOST_TEST(r.body ==
             R"({"keys":2,"versions_removed":5,"tables_checked":4,"tables_ruled_out":2,)"
             R"("rewritten":[{"old_num":7,"new_num":12,"tier":1,"old_bytes":1000,"new_bytes":900},)"
             R"({"old_num":9,"new_num":null,"tier":0,"old_bytes":300,"new_bytes":0}],)"
             R"("files_removed":["000007.sst","000009.sst","000003.log"],)"
             R"("bytes_read":1300,"bytes_written":900,"live_bytes":5000,"elapsed_micros":1234})");
  BOOST_TEST(st.calls == 1);
  BOOST_TEST((st.last_keys == std::vector<std::string>{"user/1", "user/2"}));
}

BOOST_AUTO_TEST_CASE(base64_keys_and_encoding_errors) {
  RecordingStore st;
  Server srv({}, &st);
  std::string bin("a\0\xff", 3);
  auto r = PostPurge(srv, R"({"encoding":"base64","keys":[")" + Base64Encode(bin) + R"("]})");
  BOOST_TEST(r.status == 200);
  BOOST_TEST((st.last_keys == std::vector<std::string>{bin}));

  ExpectError(PostPurge(srv, R"({"keys":["a"],"encoding":"hex"})"), 400, "invalid encoding");
  r = PostPurge(srv, R"({"keys":["!!!"],"encoding":"base64"})");
  BOOST_TEST(r.status == 400);
  BOOST_TEST(StartsWith(ErrorMessage(r.body), "invalid base64: "));
  BOOST_TEST(st.calls == 1);  // a bad request never reaches the store
}

BOOST_AUTO_TEST_CASE(request_validation) {
  RecordingStore st;
  Server srv({}, &st);
  for (const char* body : {"{}", R"({"keys":null})"}) {
    ExpectError(PostPurge(srv, body), 400, "invalid parameter: keys");
  }
  for (const char* body : {R"({"keys":"a"})", R"({"keys":[1]})", "[1]"}) {
    auto r = PostPurge(srv, body);
    BOOST_TEST(r.status == 400, body);
    BOOST_TEST(StartsWith(ErrorMessage(r.body), "invalid json: "), body);
  }
  ExpectError(PostPurge(srv, "  "), 400, "invalid json: empty body");
  ExpectError(srv.Do("POST", "/v1/purge"), 400, "invalid json: empty body");
  BOOST_TEST(st.calls == 0);
}

BOOST_AUTO_TEST_CASE(key_count_limit) {
  RecordingStore st;
  Server srv({}, &st);
  auto body = [](size_t n) {
    std::string b = "{\"keys\":[";
    for (size_t i = 0; i < n; i++) b += i ? ",\"k\"" : "\"k\"";
    return b + "]}";
  };
  ExpectError(PostPurge(srv, body(cadicont::kMaxPurgeKeys + 1)), 400, "invalid parameter: keys");
  BOOST_TEST(st.calls == 0);
  BOOST_TEST(PostPurge(srv, body(cadicont::kMaxPurgeKeys)).status == 200);
  BOOST_TEST(st.last_keys.size() == cadicont::kMaxPurgeKeys);
}

BOOST_AUTO_TEST_CASE(store_errors) {
  RecordingStore st;
  Server srv({}, &st);
  st.result = lsm::Status::EmptyKey();
  ExpectError(PostPurge(srv, R"({"keys":[""]})"), 400, "empty key");
  st.result = lsm::Status::Closed();
  ExpectError(PostPurge(srv, R"({"keys":["a"]})"), 503, "database closed");
  st.result = lsm::Status::IOError("boom");
  ExpectError(PostPurge(srv, R"({"keys":["a"]})"), 500, "internal error: boom");
}

BOOST_AUTO_TEST_CASE(methods_and_auth) {
  RecordingStore st;
  Config c;
  c.token = "s3cret";
  Server srv(c, &st);
  const std::map<std::string, std::string> auth = {{"Authorization", "Bearer s3cret"}};
  ExpectError(srv.Do("POST", "/v1/purge", std::string(R"({"keys":["a"]})")), 401, "unauthorized");
  for (const char* m : {"GET", "HEAD", "PUT", "DELETE"}) {
    auto r = srv.Do(m, "/v1/purge", std::nullopt, auth);
    BOOST_TEST(r.status == 405, m);
    BOOST_TEST(r.Header("Allow") == "POST", m);
  }
  BOOST_TEST(srv.Do("POST", "/v1/purge", std::string(R"({"keys":["a"]})"), auth).status == 200);
  BOOST_TEST(st.calls == 1);
}

BOOST_AUTO_TEST_CASE(oversized_body) {
  RecordingStore st;
  Config c;
  c.max_body_bytes = 64;
  Server srv(c, &st);
  ExpectError(PostPurge(srv, "{\"keys\":[\"" + std::string(200, 'a') + "\"]}"), 413,
              "request body too large");
  BOOST_TEST(st.calls == 0);
}

BOOST_AUTO_TEST_CASE(access_log_has_no_keys) {
  RecordingStore st;
  std::mutex mu;
  std::vector<std::string> lines;
  Config c;
  c.logger = [&](const std::string& l) {
    std::lock_guard g(mu);
    lines.push_back(l);
  };
  Server srv(c, &st);
  BOOST_TEST(PostPurge(srv, R"({"keys":["user/secret-key-1"]})").status == 200);
  std::lock_guard g(mu);
  BOOST_REQUIRE(!lines.empty());
  for (const std::string& l : lines) BOOST_TEST(l.find("secret-key") == std::string::npos, l);
  BOOST_TEST(StartsWith(lines.back(), "POST /v1/purge 200 "));
}

// A real database behind the handler: after the purge answers 200, the secret is in no file.
BOOST_AUTO_TEST_CASE(end_to_end_removes_bytes_from_files) {
  testutil::TempDir dir;
  lsm::Options o;
  o.sync_mode = lsm::SyncMode::kNever;
  auto db = testutil::OpenDB(dir.path(), o);
  cadicont::DBStore store(db.get());
  Server srv({}, &store);

  const std::string key = "user/secret-key-1";
  const std::string old_value = "OLD-SECRET-VALUE-0123456789";
  const std::string new_value = "NEW-SECRET-VALUE-9876543210";
  auto put = [&](const std::string& k, const std::string& v) {
    BOOST_REQUIRE(srv.Do("PUT", "/v1/kv/" + k, v).status == 204);
  };
  put(key, old_value);
  put("user/other", "keep-me");
  BOOST_REQUIRE(srv.Do("POST", "/v1/admin/flush").status == 200);
  put(key, new_value);
  BOOST_REQUIRE(srv.Do("POST", "/v1/admin/flush").status == 200);
  BOOST_REQUIRE(srv.Do("DELETE", "/v1/kv/" + key).status == 204);

  // Raw bytes of every file in the directory.
  auto all_bytes = [&] {
    std::string all;
    for (const auto& e : std::filesystem::directory_iterator(dir.path())) {
      if (e.is_regular_file()) all += testutil::ReadFile(e.path().string());
    }
    return all;
  };
  // Before the purge the values are still on disk, which is what makes the check below mean something.
  const std::string before = all_bytes();
  BOOST_REQUIRE(before.find(old_value) != std::string::npos);
  BOOST_REQUIRE(before.find(new_value) != std::string::npos);

  auto r = PostPurge(srv, R"({"keys":["user/secret-key-1"]})");
  BOOST_REQUIRE_MESSAGE(r.status == 200, r.body);
  auto rec = json::parse(r.body).as_object();
  BOOST_TEST(rec.at("keys").to_number<int64_t>() == 1);
  BOOST_TEST(rec.at("versions_removed").to_number<int64_t>() >= 2);
  BOOST_TEST(!rec.at("rewritten").as_array().empty());
  BOOST_TEST(rec.at("live_bytes").to_number<int64_t>() > 0);

  const std::string after = all_bytes();
  BOOST_TEST(after.find(old_value) == std::string::npos);
  BOOST_TEST(after.find(new_value) == std::string::npos);
  BOOST_TEST(after.find(key) == std::string::npos);
  BOOST_TEST(srv.Do("GET", "/v1/kv/" + key).status == 404);
  BOOST_TEST(srv.Do("GET", "/v1/kv/user/other").body == "keep-me");
  auto stats = json::parse(srv.Do("GET", "/v1/stats").body).as_object();
  BOOST_TEST(stats.at("purges").to_number<int64_t>() == 1);
}

BOOST_AUTO_TEST_SUITE_END()
