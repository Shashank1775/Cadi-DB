#include <boost/test/unit_test.hpp>

#include "server_test_util.h"

using namespace stest;
using cadicont::Config;

namespace {
Config WithToken(const std::string& t) {
  Config c;
  c.token = t;
  return c;
}
Config WithMaxBody(int64_t n) {
  Config c;
  c.max_body_bytes = n;
  return c;
}
}  // namespace

BOOST_AUTO_TEST_SUITE(kv)

BOOST_AUTO_TEST_CASE(health) {
  Server srv;
  auto r = srv.Do("GET", "/health");
  BOOST_TEST(r.status == 200);
  BOOST_TEST(r.body == R"({"status":"ok","version":"dev"})");
  BOOST_TEST(r.Header("Content-Type") == "application/json");

  Config c;
  c.version = "1.2.3";
  Server srv2(c);
  BOOST_TEST(srv2.Do("GET", "/health").body == R"({"status":"ok","version":"1.2.3"})");

  r = srv.Do("HEAD", "/health");
  BOOST_TEST(r.status == 200);
  BOOST_TEST(r.body.empty());
  BOOST_TEST(r.Header("Content-Length") == "31");
}

BOOST_AUTO_TEST_CASE(health_with_token_no_auth) {
  Server srv(WithToken("s3cret"));
  for (const char* m : {"GET", "HEAD"}) BOOST_TEST(srv.Do(m, "/health").status == 200);
}

BOOST_AUTO_TEST_CASE(put_get) {
  Server srv;
  BOOST_TEST(srv.Do("PUT", "/v1/kv/hello", std::string("world")).status == 204);
  auto r = srv.Do("GET", "/v1/kv/hello");
  BOOST_TEST(r.status == 200);
  BOOST_TEST(r.body == "world");
  BOOST_TEST(r.Header("Content-Type") == "application/octet-stream");
  BOOST_TEST(r.Header("Content-Length") == "5");
}

BOOST_AUTO_TEST_CASE(empty_value) {
  Server srv;
  BOOST_TEST(srv.Do("PUT", "/v1/kv/empty", std::string()).status == 204);
  auto r = srv.Do("GET", "/v1/kv/empty");
  BOOST_TEST(r.status == 200);
  BOOST_TEST(r.Header("Content-Length") == "0");
  BOOST_TEST(r.body.empty());
  // A PUT without any body is an empty value as well.
  BOOST_TEST(srv.Do("PUT", "/v1/kv/nobody").status == 204);
  BOOST_TEST(srv.store().MustGet("nobody").empty());
}

BOOST_AUTO_TEST_CASE(binary_round_trip) {
  Server srv;
  std::string bin;
  for (int i = 0; i < 256; i++) bin.push_back(static_cast<char>(i));
  BOOST_TEST(srv.Do("PUT", "/v1/kv/bin", bin).status == 204);
  auto r = srv.Do("GET", "/v1/kv/bin");
  BOOST_TEST(r.status == 200);
  BOOST_TEST(r.body == bin);
}

BOOST_AUTO_TEST_CASE(get_missing_and_head) {
  Server srv;
  ExpectError(srv.Do("GET", "/v1/kv/nope"), 404, "not found");
  srv.Do("PUT", "/v1/kv/h", std::string("abc"));
  auto r = srv.Do("HEAD", "/v1/kv/h");
  BOOST_TEST(r.status == 200);
  BOOST_TEST(r.Header("Content-Length") == "3");
  BOOST_TEST(r.body.empty());
  r = srv.Do("HEAD", "/v1/kv/nope");
  BOOST_TEST(r.status == 404);
  BOOST_TEST(r.body.empty());
}

BOOST_AUTO_TEST_CASE(delete_key) {
  Server srv;
  srv.Do("PUT", "/v1/kv/d", std::string("x"));
  BOOST_TEST(srv.Do("DELETE", "/v1/kv/d").status == 204);
  ExpectError(srv.Do("GET", "/v1/kv/d"), 404, "not found");
  BOOST_TEST(srv.Do("DELETE", "/v1/kv/never-existed").status == 204);
}

BOOST_AUTO_TEST_CASE(key_forms) {
  Server srv;
  auto& st = srv.store();
  BOOST_TEST(srv.Do("PUT", "/v1/kv/a%2Fb", std::string("slash")).status == 204);
  BOOST_TEST(st.MustGet("a/b") == "slash");
  auto r = srv.Do("GET", "/v1/kv?key=a%2Fb");
  BOOST_TEST((r.status == 200 && r.body == "slash"));
  r = srv.Do("GET", "/v1/kv/a/b");
  BOOST_TEST((r.status == 200 && r.body == "slash"));
  BOOST_TEST(srv.Do("PUT", "/v1/kv?key=.", std::string("dot")).status == 204);
  BOOST_TEST(srv.Do("PUT", "/v1/kv?key=..", std::string("dotdot")).status == 204);
  BOOST_TEST(st.MustGet(".") == "dot");
  BOOST_TEST(st.MustGet("..") == "dotdot");
  BOOST_TEST(srv.Do("GET", "/v1/kv?key=.").body == "dot");
  BOOST_TEST(srv.Do("GET", "/v1/kv?key=..").body == "dotdot");
  BOOST_TEST(srv.Do("PUT", "/v1/kv/%E2%9C%93", std::string("check")).status == 204);
  BOOST_TEST(st.MustGet("\xe2\x9c\x93") == "check");
  BOOST_TEST(srv.Do("PUT", "/v1/kv/a+b", std::string("plus")).status == 204);
  BOOST_TEST(st.MustGet("a+b") == "plus");
  BOOST_TEST(srv.Do("PUT", "/v1/kv/a%25b", std::string("pct")).status == 204);
  BOOST_TEST(st.MustGet("a%b") == "pct");
  BOOST_TEST(srv.Do("PUT", "/v1/kv?key=sp+ace", std::string("q")).status == 204);
  BOOST_TEST(st.MustGet("sp ace") == "q");
  BOOST_TEST(srv.Do("DELETE", "/v1/kv?key=a%2Fb").status == 204);
  BOOST_TEST(st.Missing("a/b"));
}

BOOST_AUTO_TEST_CASE(empty_key) {
  Server srv;
  ExpectError(srv.Do("GET", "/v1/kv/"), 400, "empty key");
  ExpectError(srv.Do("GET", "/v1/kv"), 400, "empty key");
  ExpectError(srv.Do("PUT", "/v1/kv", std::string("x")), 400, "empty key");
  ExpectError(srv.Do("DELETE", "/v1/kv?key="), 400, "empty key");
}

BOOST_AUTO_TEST_CASE(key_too_large) {
  Server srv;
  ExpectError(srv.Do("PUT", "/v1/kv/" + std::string(lsm::kMaxKeySize + 1, 'k'), std::string("v")),
              400, "key too large");
}

BOOST_AUTO_TEST_CASE(body_limit) {
  Server srv(WithMaxBody(10));
  ExpectError(srv.Do("PUT", "/v1/kv/big", std::string(11, 'x')), 413, "request body too large");
  BOOST_TEST(srv.Do("PUT", "/v1/kv/exact", std::string(10, 'x')).status == 204);
}

BOOST_AUTO_TEST_CASE(chunked_body_limit) {
  Server srv(WithMaxBody(10));
  auto send = [&](const std::string& chunks) {
    int fd = Connect(srv.port());
    SendAll(fd, "PUT /v1/kv/c HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n" + chunks);
    boost::beast::flat_buffer buf;
    auto r = ReadResponse(fd, buf);
    ::close(fd);
    return r;
  };
  BOOST_TEST(send("5\r\nhello\r\n5\r\nworld\r\n0\r\n\r\n").status == 204);
  BOOST_TEST(srv.store().MustGet("c") == "helloworld");
  ExpectError(send("6\r\nhello!\r\n5\r\nworld\r\n0\r\n\r\n"), 413, "request body too large");
}

BOOST_AUTO_TEST_CASE(injected_errors) {
  Server srv;
  auto& st = srv.store();
  st.SetErr(lsm::Status::ValueTooLarge());
  ExpectError(srv.Do("PUT", "/v1/kv/k", std::string("v")), 413, "value too large");
  st.SetErr(lsm::Status::Closed());
  ExpectError(srv.Do("GET", "/v1/kv/k"), 503, "database closed");
  BOOST_TEST(srv.Do("HEAD", "/v1/kv/k").status == 503);
  ExpectError(srv.Do("PUT", "/v1/kv/k", std::string("v")), 503, "database closed");
  ExpectError(srv.Do("DELETE", "/v1/kv/k"), 503, "database closed");
  st.SetErr(lsm::Status::IOError("boom"));
  ExpectError(srv.Do("GET", "/v1/kv/k"), 500, "internal error: boom");
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(admin)

BOOST_AUTO_TEST_CASE(stats_fields) {
  Server srv;
  auto r = srv.Do("GET", "/v1/stats");
  BOOST_TEST(r.status == 200);
  BOOST_TEST(r.Header("Content-Type") == "application/json");
  auto v = boost::json::parse(r.body).as_object();
  std::vector<std::string> keys = {
      "memtable_bytes", "memtable_entries", "immutable_memtables", "tables", "tables_per_tier",
      "table_bytes", "table_entries", "next_file_num", "bloom_enabled", "sync_mode",
      "auto_compaction", "gets", "puts", "deletes", "batches", "scans", "write_groups",
      "wal_syncs", "wal_bytes", "write_stalls", "flushes", "compactions",
      "compaction_bytes_written", "purges", "table_probes", "bloom_checks", "bloom_negatives",
      "bloom_false_positives", "table_block_reads"};
  BOOST_TEST(keys.size() == 29u);
  size_t i = 0;
  for (const auto& kv : v) {
    BOOST_REQUIRE(i < keys.size());
    BOOST_TEST(std::string(kv.key()) == keys[i]);  // same order as the API docs
    i++;
  }
  BOOST_TEST(i == keys.size());
  BOOST_TEST(v.at("tables_per_tier").is_array());
}

BOOST_AUTO_TEST_CASE(stats_counts_puts) {
  Server srv;
  BOOST_TEST(srv.Do("PUT", "/v1/kv/s", std::string("1")).status == 204);
  auto v = boost::json::parse(srv.Do("GET", "/v1/stats").body).as_object();
  BOOST_TEST(v.at("puts").to_number<int64_t>() == 1);
  BOOST_TEST(std::string(v.at("sync_mode").as_string()) == "never");
}

BOOST_AUTO_TEST_CASE(flush_and_compact) {
  Server srv;
  srv.Do("PUT", "/v1/kv/f", std::string("v"));
  auto r = srv.Do("POST", "/v1/admin/flush");
  BOOST_TEST(r.status == 200);
  BOOST_TEST(r.body == R"({"ok":true})");
  BOOST_TEST(srv.store().flushes() == 1);
  BOOST_TEST(srv.store().GetStats().tables == 1);
  r = srv.Do("POST", "/v1/admin/compact");
  BOOST_TEST(r.status == 200);
  BOOST_TEST(r.body == R"({"ok":true})");
}

BOOST_AUTO_TEST_CASE(closed) {
  Server srv;
  srv.store().SetErr(lsm::Status::Closed());
  ExpectError(srv.Do("POST", "/v1/admin/flush"), 503, "database closed");
  ExpectError(srv.Do("POST", "/v1/admin/compact"), 503, "database closed");
}

BOOST_AUTO_TEST_CASE(bloom) {
  Server srv;
  struct Case {
    const char* q;
    bool want;
  };
  for (Case c : {Case{"enabled=false", false}, Case{"enabled=true", true}, Case{"enabled=0", false},
                 Case{"enabled=1", true}}) {
    auto r = srv.Do("POST", std::string("/v1/admin/bloom?") + c.q);
    BOOST_TEST(r.status == 200);
    BOOST_TEST(r.body == (c.want ? R"({"bloom_enabled":true})" : R"({"bloom_enabled":false})"));
    BOOST_TEST(srv.store().BloomEnabled() == c.want);
  }
  for (const char* p : {"/v1/admin/bloom", "/v1/admin/bloom?enabled=", "/v1/admin/bloom?enabled=yes",
                        "/v1/admin/bloom?enabled=TRUE"}) {
    ExpectError(srv.Do("POST", p), 400, "invalid parameter: enabled");
  }
}

BOOST_AUTO_TEST_CASE(flush_wrong_method) {
  Server srv;
  auto r = srv.Do("GET", "/v1/admin/flush");
  ExpectError(r, 405, "method not allowed");
  BOOST_TEST(r.Header("Allow") == "POST");
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(middleware)

BOOST_AUTO_TEST_CASE(auth_required) {
  Server srv(WithToken("s3cret"));
  auto r = srv.Do("GET", "/v1/stats");
  ExpectError(r, 401, "unauthorized");
  BOOST_TEST(r.Header("WWW-Authenticate") == "Bearer");
  struct Case {
    const char* auth;
    int status;
  };
  for (Case c : {Case{"Bearer wrong", 401}, Case{"Basic s3cret", 401}, Case{"Bearer s3cret", 200},
                 Case{"bearer s3cret", 200}, Case{"Bearer", 401}, Case{"Bearer  s3cret", 401},
                 Case{"Bearer s3cret ", 200} /* trailing whitespace is not part of a header value */}) {
    r = srv.Do("GET", "/v1/stats", std::nullopt, {{"Authorization", c.auth}});
    BOOST_TEST(r.status == c.status, c.auth);
    if (c.status == 401) ExpectError(r, 401, "unauthorized");
  }
}

BOOST_AUTO_TEST_CASE(unknown_route_auth) {
  Server srv(WithToken("s3cret"));
  ExpectError(srv.Do("GET", "/nope"), 401, "unauthorized");
  ExpectError(srv.Do("GET", "/nope", std::nullopt, {{"Authorization", "Bearer s3cret"}}), 404, "not found");
}

BOOST_AUTO_TEST_CASE(auth_before_body) {
  Config c;
  c.token = "s3cret";
  c.max_body_bytes = 4;
  Server srv(c);
  ExpectError(srv.Do("PUT", "/v1/kv/k", std::string(100, 'x')), 401, "unauthorized");
}

BOOST_AUTO_TEST_CASE(no_token_open) {
  Server srv;
  BOOST_TEST(srv.Do("GET", "/v1/stats").status == 200);
}

BOOST_AUTO_TEST_CASE(catch_all) {
  Server srv;
  ExpectError(srv.Do("GET", "/nope"), 404, "not found");
  ExpectError(srv.Do("GET", "/v1"), 404, "not found");
  ExpectError(srv.Do("POST", "/v1/nope"), 404, "not found");
  ExpectError(srv.Do("GET", "/v1/kvx"), 404, "not found");
}

BOOST_AUTO_TEST_CASE(method_not_allowed) {
  Server srv;
  auto r = srv.Do("POST", "/v1/stats");
  ExpectError(r, 405, "method not allowed");
  BOOST_TEST(r.Header("Allow") == "GET, HEAD");
  r = srv.Do("GET", "/v1/mget");
  ExpectError(r, 405, "method not allowed");
  BOOST_TEST(r.Header("Allow") == "POST");
  r = srv.Do("POST", "/v1/kv/x");
  ExpectError(r, 405, "method not allowed");
  BOOST_TEST(r.Header("Allow") == "GET, HEAD, PUT, DELETE");
  BOOST_TEST(srv.Do("PUT", "/v1/scan").status == 405);
  r = srv.Do("PATCH", "/v1/kv/x");
  BOOST_TEST(r.status == 405);
  BOOST_TEST(r.Header("Allow") == "GET, HEAD, PUT, DELETE");
}

BOOST_AUTO_TEST_CASE(request_logging) {
  std::vector<std::string> lines;
  std::mutex mu;
  Config c;
  c.logger = [&](const std::string& s) {
    std::lock_guard l(mu);
    lines.push_back(s);
  };
  TestStore store;
  cadicont::Handler h(&store, c);
  cadicont::Request req;
  req.method = "GET";
  req.path = "/v1/kv/missing";
  BOOST_TEST(h.Serve(req).status == 404);
  req.method = "PUT";
  req.path = "/v1/kv/k";
  req.body = "v";
  BOOST_TEST(h.Serve(req).status == 204);
  req.method = "GET";
  req.path = "/health";
  BOOST_TEST(h.Serve(req).status == 200);
  BOOST_REQUIRE(lines.size() == 3u);
  BOOST_TEST(StartsWith(lines[0], "GET /v1/kv/missing 404 "));
  BOOST_TEST(StartsWith(lines[1], "PUT /v1/kv/k 204 "));
  BOOST_TEST(StartsWith(lines[2], "GET /health 200 "));
}

BOOST_AUTO_TEST_SUITE_END()
