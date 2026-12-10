#include <boost/test/unit_test.hpp>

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
