// Tests for the cadicont command: configuration, health probes and a full run.

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <boost/test/unit_test.hpp>
#include <future>
#include <map>
#include <sstream>
#include <thread>

#include "server_test_util.h"
#include "test_util.h"
#include "tools/cadicont/app.h"
#include "tools/common/http_client.h"

using namespace cadicont;
using namespace std::chrono_literals;

namespace {

Getenv EnvFrom(std::map<std::string, std::string> m) {
  return [m](const std::string& k) {
    auto it = m.find(k);
    return it == m.end() ? std::string() : it->second;
  };
}

AppConfig MustParse(const std::vector<std::string>& args, std::map<std::string, std::string> env = {}) {
  AppConfig cfg;
  std::string err;
  std::ostringstream discard;
  ParseResult r = ParseConfig(args, EnvFrom(std::move(env)), discard, &cfg, &err);
  BOOST_REQUIRE_MESSAGE(r == ParseResult::kOk, "ParseConfig error: " + err);
  return cfg;
}

bool ParseFails(const std::vector<std::string>& args, std::map<std::string, std::string> env = {}) {
  AppConfig cfg;
  std::string err;
  std::ostringstream discard;
  return ParseConfig(args, EnvFrom(std::move(env)), discard, &cfg, &err) == ParseResult::kError && !err.empty();
}

// StatusServer answers every request on a loopback port with a fixed status.
class StatusServer {
 public:
  explicit StatusServer(int status) : status_(status) {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    BOOST_REQUIRE(::bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
    socklen_t len = sizeof a;
    ::getsockname(fd_, reinterpret_cast<sockaddr*>(&a), &len);
    port_ = ntohs(a.sin_port);
    ::listen(fd_, 8);
    thread_ = std::thread([this] {
      for (;;) {
        int c = ::accept(fd_, nullptr, nullptr);
        if (c < 0 || stop_) {
          if (c >= 0) ::close(c);
          return;
        }
        char buf[4096];
        (void)::read(c, buf, sizeof buf);
        std::string resp = "HTTP/1.1 " + std::to_string(status_) + " X\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        (void)::write(c, resp.data(), resp.size());
        ::close(c);
      }
    });
  }
  ~StatusServer() {
    stop_ = true;
    int c = stest::Connect(port_);  // unblock accept
    if (c >= 0) ::close(c);
    thread_.join();
    ::close(fd_);
  }
  std::string Addr() const { return "127.0.0.1:" + std::to_string(port_); }

 private:
  int status_;
  int fd_ = -1;
  int port_ = 0;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

}  // namespace

BOOST_AUTO_TEST_SUITE(cadicont_app)

BOOST_AUTO_TEST_CASE(defaults) {
  AppConfig c = MustParse({});
  BOOST_TEST(c.addr == ":7070");
  BOOST_TEST(c.data == "./data");
  BOOST_TEST(c.token == "");
  BOOST_TEST((c.sync_mode == lsm::SyncMode::kAlways));
  BOOST_TEST((c.sync_interval == 100ms));
  BOOST_TEST(c.memtable_mb == 4);
  BOOST_TEST(c.bloom_bits == 10);
  BOOST_TEST(c.fanout == 4);
  BOOST_TEST(c.max_body_mb == 16);
  BOOST_TEST(!c.healthcheck);
  BOOST_TEST(!c.show_version);
}

BOOST_AUTO_TEST_CASE(env_overrides_defaults) {
  AppConfig c = MustParse({}, {{"CADICONT_ADDR", "127.0.0.1:9999"},
                               {"CADICONT_DATA", "/var/lib/cadi"},
                               {"CADICONT_TOKEN", "secret"},
                               {"CADICONT_SYNC", "interval"},
                               {"CADICONT_SYNC_INTERVAL", "250ms"},
                               {"CADICONT_MEMTABLE_MB", "8"},
                               {"CADICONT_BLOOM_BITS", "12"},
                               {"CADICONT_FANOUT", "6"},
                               {"CADICONT_MAX_BODY_MB", "32"}});
  BOOST_TEST(c.addr == "127.0.0.1:9999");
  BOOST_TEST(c.data == "/var/lib/cadi");
  BOOST_TEST(c.token == "secret");
  BOOST_TEST((c.sync_mode == lsm::SyncMode::kInterval));
  BOOST_TEST((c.sync_interval == 250ms));
  BOOST_TEST(c.memtable_mb == 8);
  BOOST_TEST(c.bloom_bits == 12);
  BOOST_TEST(c.fanout == 6);
  BOOST_TEST(c.max_body_mb == 32);
}

BOOST_AUTO_TEST_CASE(flag_overrides_env) {
  AppConfig c = MustParse({"-addr", ":2", "-memtable-mb", "16"}, {{"CADICONT_ADDR", ":1"}, {"CADICONT_MEMTABLE_MB", "8"}});
  BOOST_TEST(c.addr == ":2");
  BOOST_TEST(c.memtable_mb == 16);
}

BOOST_AUTO_TEST_CASE(invalid_env) {
  for (auto env : std::vector<std::map<std::string, std::string>>{{{"CADICONT_MEMTABLE_MB", "abc"}},
                                                                  {{"CADICONT_SYNC", "sometimes"}},
                                                                  {{"CADICONT_SYNC_INTERVAL", "fast"}},
                                                                  {{"CADICONT_FANOUT", "x"}},
                                                                  {{"CADICONT_BLOOM_BITS", "x"}},
                                                                  {{"CADICONT_MAX_BODY_MB", "x"}}}) {
    BOOST_TEST(ParseFails({}, env), "env " << env.begin()->first << "=" << env.begin()->second);
  }
  // A malformed variable is an error even when the flag is given.
  BOOST_TEST(ParseFails({"-memtable-mb", "8"}, {{"CADICONT_MEMTABLE_MB", "abc"}}));
}

BOOST_AUTO_TEST_CASE(invalid_flags) {
  for (auto args : std::vector<std::vector<std::string>>{{"-memtable-mb", "0"},
                                                         {"-fanout", "1"},
                                                         {"-max-body-mb", "0"},
                                                         {"-bloom-bits=-1"},
                                                         {"-sync", "bogus"},
                                                         {"-sync-interval", "0s"},
                                                         {"-nope"},
                                                         {"extra"}}) {
    BOOST_TEST(ParseFails(args), "args " << args[0]);
  }
}

BOOST_AUTO_TEST_CASE(real_main) {
  std::ostringstream out, err;
  auto never = [] { return false; };
  BOOST_TEST(RealMain({"-version"}, EnvFrom({}), out, err, never) == 0);
  BOOST_TEST(out.str() == std::string("cadicont ") + kVersion + "\n");

  out.str("");
  err.str("");
  BOOST_TEST(RealMain({"-fanout", "1"}, EnvFrom({}), out, err, never) == 2);
  BOOST_TEST(err.str().find("fanout") != std::string::npos);
  BOOST_TEST(err.str().rfind("cadicont: ", 0) == 0);

  out.str("");
  err.str("");
  BOOST_TEST(RealMain({"-h"}, EnvFrom({}), out, err, never) == 0);
  BOOST_TEST(err.str().find("-memtable-mb") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(lsm_options) {
  AppConfig c;
  c.bloom_bits = 0;
  c.memtable_mb = 8;
  c.fanout = 6;
  c.sync_mode = lsm::SyncMode::kNever;
  c.sync_interval = 250ms;
  bool called = false;
  lsm::Options o = LsmOptions(c, [&](const std::string&) { called = true; });
  BOOST_TEST(o.bloom_bits_per_key == -1);
  BOOST_TEST(o.memtable_size == (int64_t{8} << 20));
  BOOST_TEST(o.tier_fanout == 6);
  BOOST_TEST((o.sync_mode == lsm::SyncMode::kNever));
  BOOST_TEST((o.sync_interval == 250ms));
  BOOST_REQUIRE(o.logger);
  o.logger("x");
  BOOST_TEST(called);
  c.bloom_bits = 12;
  BOOST_TEST(LsmOptions(c, nullptr).bloom_bits_per_key == 12);
}

BOOST_AUTO_TEST_CASE(server_config) {
  AppConfig c;
  c.max_body_mb = 16;
  c.token = "tok";
  Config sc = ServerConfig(c, [](const std::string&) {});
  BOOST_TEST(sc.max_body_bytes == (int64_t{16} << 20));
  BOOST_TEST(sc.version == kVersion);
  BOOST_TEST(sc.token == "tok");
  BOOST_TEST(static_cast<bool>(sc.logger));
}

BOOST_AUTO_TEST_CASE(health_url) {
  struct Case {
    std::string addr, want;
    bool ok;
  };
  for (const Case& c : std::vector<Case>{{":7070", "http://127.0.0.1:7070/health", true},
                                         {"0.0.0.0:8080", "http://127.0.0.1:8080/health", true},
                                         {"[::]:7070", "http://127.0.0.1:7070/health", true},
                                         {"localhost:9000", "http://localhost:9000/health", true},
                                         {"[::1]:7070", "http://[::1]:7070/health", true},
                                         {"nonsense", "", false}}) {
    std::string url;
    BOOST_TEST(HealthUrl(c.addr, &url) == c.ok, c.addr);
    if (c.ok) BOOST_TEST(url == c.want);
  }
}

BOOST_AUTO_TEST_CASE(run_healthcheck) {
  {
    stest::Server ok;  // the real handler answers /health with 200
    BOOST_TEST(RunHealthcheck("127.0.0.1:" + std::to_string(ok.port()), 1s) == 0);
  }
  {
    StatusServer bad(503);
    BOOST_TEST(RunHealthcheck(bad.Addr(), 1s) == 1);
  }
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a);
  socklen_t len = sizeof a;
  ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
  int port = ntohs(a.sin_port);
  ::close(fd);
  BOOST_TEST(RunHealthcheck("127.0.0.1:" + std::to_string(port), 1s) == 1);
}

BOOST_AUTO_TEST_CASE(run_integration) {
  testutil::TempDir dir;
  AppConfig cfg = MustParse({"-addr", "127.0.0.1:0", "-data", dir.path(), "-sync", "never"});
  std::atomic<bool> stop{false};
  std::promise<std::string> ready;
  auto addr_future = ready.get_future();
  auto discard = [](const std::string&) {};
  std::future<int> done = std::async(std::launch::async, [&] {
    return Run(cfg, discard, [&] { return stop.load(); }, [&](const std::string& a) { ready.set_value(a); });
  });
  BOOST_REQUIRE(addr_future.wait_for(10s) == std::future_status::ready);
  std::string addr = addr_future.get();
  std::string host, port, path;
  BOOST_REQUIRE(ParseHttpUrl("http://" + addr, &host, &port, &path));

  HttpClient client(host, port, 5s);
  HttpResult res;
  BOOST_REQUIRE(client.Do("GET", "/health", nullptr, {}, &res).ok());
  BOOST_TEST(res.status == 200);
  std::string body = "y";
  BOOST_REQUIRE(client.Do("PUT", "/v1/kv/x", &body, {}, &res).ok());
  BOOST_TEST(res.status == 204);
  client.Close();

  stop = true;
  BOOST_REQUIRE(done.wait_for(20s) == std::future_status::ready);
  BOOST_TEST(done.get() == 0);

  // Reopening the same directory proves Close released the lock and kept the write.
  auto db = testutil::OpenDB(dir.path(), LsmOptions(cfg, nullptr));
  std::string v;
  BOOST_REQUIRE(db->Get("x", &v).ok());
  BOOST_TEST(v == "y");
  BOOST_TEST(db->Close().ok());
}

BOOST_AUTO_TEST_SUITE_END()
