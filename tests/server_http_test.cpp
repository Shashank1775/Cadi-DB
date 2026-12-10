#include <boost/test/unit_test.hpp>

#include <future>

#include "server_test_util.h"

using namespace stest;
using namespace std::chrono_literals;

namespace {

HttpResponse ReadOne(int fd, boost::beast::flat_buffer& buf, bool head = false) {
  return ReadResponse(fd, buf, head);
}

// ReadRaw reads whatever arrives within the timeout.
std::string ReadRaw(int fd, std::chrono::milliseconds timeout = 2000ms) {
  timeval tv{static_cast<time_t>(timeout.count() / 1000), static_cast<suseconds_t>(timeout.count() % 1000 * 1000)};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  std::string out;
  char buf[4096];
  for (;;) {
    ssize_t n = ::recv(fd, buf, sizeof buf, 0);
    if (n <= 0) break;
    out.append(buf, n);
  }
  return out;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(http_server)

BOOST_AUTO_TEST_CASE(keep_alive_and_pipelining) {
  Server srv;
  int fd = Connect(srv.port());
  BOOST_REQUIRE(fd >= 0);
  boost::beast::flat_buffer buf;
  for (int i = 0; i < 3; i++) {
    SendAll(fd, "PUT /v1/kv/k" + std::to_string(i) + " HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\n\r\nv");
    BOOST_TEST(ReadOne(fd, buf).status == 204);
  }
  // Two pipelined requests in one write.
  SendAll(fd, "GET /v1/kv/k0 HTTP/1.1\r\nHost: x\r\n\r\nHEAD /v1/kv/k1 HTTP/1.1\r\nHost: x\r\n\r\n");
  auto a = ReadOne(fd, buf);
  auto b = ReadOne(fd, buf, true);
  BOOST_TEST(a.status == 200);
  BOOST_TEST(a.body == "v");
  BOOST_TEST(b.status == 200);
  BOOST_TEST(b.Header("Content-Length") == "1");
  ::close(fd);
}

BOOST_AUTO_TEST_CASE(http10_closes_by_default) {
  Server srv;
  int fd = Connect(srv.port());
  SendAll(fd, "GET /health HTTP/1.0\r\n\r\n");
  std::string raw = ReadRaw(fd);
  BOOST_TEST(StartsWith(raw, "HTTP/1.0 200 OK\r\n"));
  BOOST_TEST(raw.find("Connection: close") != std::string::npos);
  ::close(fd);
}

BOOST_AUTO_TEST_CASE(expect_continue) {
  Server srv;
  int fd = Connect(srv.port());
  SendAll(fd, "PUT /v1/kv/e HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nExpect: 100-continue\r\n\r\n");
  timeval tv{2, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  char buf[64];
  ssize_t n = ::recv(fd, buf, sizeof buf, 0);
  BOOST_REQUIRE(n > 0);
  BOOST_TEST(std::string(buf, n) == "HTTP/1.1 100 Continue\r\n\r\n");
  SendAll(fd, "hello");
  boost::beast::flat_buffer fb;
  BOOST_TEST(ReadOne(fd, fb).status == 204);
  BOOST_TEST(srv.store().MustGet("e") == "hello");
  ::close(fd);
}

BOOST_AUTO_TEST_CASE(oversized_body_closes_connection) {
  cadicont::Config c;
  c.max_body_bytes = 8;
  Server srv(c);
  int fd = Connect(srv.port());
  SendAll(fd, "PUT /v1/kv/x HTTP/1.1\r\nHost: x\r\nContent-Length: 100\r\n\r\n");
  std::string raw = ReadRaw(fd);
  BOOST_TEST(StartsWith(raw, "HTTP/1.1 413 "));
  BOOST_TEST(raw.find("Connection: close") != std::string::npos);
  BOOST_TEST(raw.find(R"({"error":"request body too large"})") != std::string::npos);
  ::close(fd);
}

BOOST_AUTO_TEST_CASE(malformed_requests) {
  Server srv;
  for (const char* req : {"garbage\r\n\r\n", "GET /v1/kv/a%zz HTTP/1.1\r\nHost: x\r\n\r\n",
                          "GET noslash HTTP/1.1\r\nHost: x\r\n\r\n"}) {
    int fd = Connect(srv.port());
    SendAll(fd, req);
    std::string raw = ReadRaw(fd);
    BOOST_TEST(StartsWith(raw, "HTTP/1.1 400 Bad Request\r\n"), req);
    ::close(fd);
  }
  // The server keeps working.
  BOOST_TEST(srv.Do("GET", "/health").status == 200);
}

BOOST_AUTO_TEST_CASE(absolute_form_target) {
  Server srv;
  srv.store().MustPut("abs", "1");
  BOOST_TEST(srv.Do("GET", "http://example.com/v1/kv/abs").body == "1");
}

BOOST_AUTO_TEST_CASE(concurrent_clients) {
  Server srv;
  std::vector<std::thread> ts;
  std::atomic<int> bad{0};
  for (int t = 0; t < 8; t++) {
    ts.emplace_back([&, t] {
      int fd = Connect(srv.port());
      boost::beast::flat_buffer buf;
      for (int i = 0; i < 100; i++) {
        std::string k = testutil::Fmt("c%d-%d", t, i);
        SendAll(fd, "PUT /v1/kv/" + k + " HTTP/1.1\r\nHost: x\r\nContent-Length: " + std::to_string(k.size()) + "\r\n\r\n" + k);
        if (ReadOne(fd, buf).status != 204) bad++;
        SendAll(fd, "GET /v1/kv/" + k + " HTTP/1.1\r\nHost: x\r\n\r\n");
        auto r = ReadOne(fd, buf);
        if (r.status != 200 || r.body != k) bad++;
      }
      ::close(fd);
    });
  }
  for (auto& t : ts) t.join();
  BOOST_TEST(bad.load() == 0);
}

BOOST_AUTO_TEST_CASE(shutdown_closes_idle_and_finishes_active) {
  auto store = std::make_unique<TestStore>();
  cadicont::Handler h(store.get(), {});
  cadicont::HttpServer srv(&h);
  BOOST_REQUIRE(srv.Listen("127.0.0.1:0").ok());
  std::thread serve([&] { (void)srv.Serve(); });

  // An idle keep-alive connection.
  int idle = Connect(srv.Port());
  boost::beast::flat_buffer buf;
  SendAll(idle, "GET /health HTTP/1.1\r\nHost: x\r\n\r\n");
  BOOST_TEST(ReadOne(idle, buf).status == 200);

  auto start = std::chrono::steady_clock::now();
  BOOST_TEST(srv.Shutdown(5s));
  serve.join();
  BOOST_TEST((std::chrono::steady_clock::now() - start) < 2s);
  BOOST_TEST(ReadRaw(idle, 500ms).empty());  // closed without a response
  ::close(idle);
  BOOST_TEST(Connect(srv.Port()) < 0);
}

BOOST_AUTO_TEST_CASE(listen_addresses) {
  TestStore store;
  cadicont::Handler h(&store, {});
  {
    cadicont::HttpServer s(&h);
    BOOST_REQUIRE(s.Listen(":0").ok());
    BOOST_TEST(s.Port() > 0);
    int fd = Connect(s.Port());  // the wildcard listener accepts IPv4 loopback
    BOOST_TEST(fd >= 0);
    ::close(fd);
  }
  {
    cadicont::HttpServer s(&h);
    BOOST_TEST(!s.Listen("nocolon").ok());
  }
  {
    cadicont::HttpServer a(&h), b(&h);
    BOOST_REQUIRE(a.Listen("127.0.0.1:0").ok());
    BOOST_TEST(!b.Listen("127.0.0.1:" + std::to_string(a.Port())).ok());
  }
}

BOOST_AUTO_TEST_CASE(header_timeout) {
  TestStore store;
  cadicont::Handler h(&store, {});
  cadicont::HttpServerOptions o;
  o.read_header_timeout = 200ms;
  o.idle_timeout = 300ms;
  cadicont::HttpServer srv(&h, o);
  BOOST_REQUIRE(srv.Listen("127.0.0.1:0").ok());
  std::thread serve([&] { (void)srv.Serve(); });
  int fd = Connect(srv.Port());
  SendAll(fd, "GET /health HTTP/1.1\r\n");  // never finishes the headers
  auto start = std::chrono::steady_clock::now();
  std::string raw = ReadRaw(fd, 3000ms);
  BOOST_TEST(raw.empty());
  BOOST_TEST((std::chrono::steady_clock::now() - start) < 2s);
  ::close(fd);
  // Idle keep-alive connections are closed after the idle timeout.
  fd = Connect(srv.Port());
  start = std::chrono::steady_clock::now();
  BOOST_TEST(ReadRaw(fd, 3000ms).empty());
  BOOST_TEST((std::chrono::steady_clock::now() - start) < 2s);
  ::close(fd);
  srv.Shutdown(1s);
  serve.join();
}

BOOST_AUTO_TEST_SUITE_END()
