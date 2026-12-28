// Shared harness for the server tests: a Store with error injection and a real
// HttpServer on a loopback port, plus a minimal blocking HTTP client.
#pragma once

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>
#include <boost/test/unit_test.hpp>

#include "server/handler.h"
#include "server/http_server.h"
#include "server/store.h"
#include "test_util.h"

namespace stest {

// TestStore is a Store backed by a real lsm::DB (SyncMode::kNever) with error
// injection and call counters. When an error is injected, every status-returning
// method returns it without touching the DB.
class TestStore : public cadicont::Store {
 public:
  TestStore() {
    lsm::Options o;
    o.sync_mode = lsm::SyncMode::kNever;
    db = testutil::OpenDB(dir_.path(), o);
  }

  void SetErr(lsm::Status s) {
    std::lock_guard l(mu_);
    err_ = std::move(s);
  }
  int writes() {
    std::lock_guard l(mu_);
    return writes_;
  }
  int flushes() {
    std::lock_guard l(mu_);
    return flushes_;
  }

  lsm::Status Get(std::string_view k, std::string* v) override {
    if (auto e = Injected()) return *e;
    return db->Get(k, v);
  }
  lsm::Status Put(std::string_view k, std::string_view v) override {
    if (auto e = Injected()) return *e;
    return db->Put(k, v);
  }
  lsm::Status Delete(std::string_view k) override {
    if (auto e = Injected()) return *e;
    return db->Delete(k);
  }
  lsm::Status Write(const lsm::Batch& b) override {
    if (auto e = Injected()) return *e;
    {
      std::lock_guard l(mu_);
      writes_++;
    }
    return db->Write(b);
  }
  lsm::Status Scan(const lsm::ScanOptions& o, lsm::ScanResult* r) override {
    if (auto e = Injected()) return *e;
    return db->Scan(o, r);
  }
  lsm::Status Flush() override {
    if (auto e = Injected()) return *e;
    {
      std::lock_guard l(mu_);
      flushes_++;
    }
    return db->Flush();
  }
  lsm::Status Compact() override {
    if (auto e = Injected()) return *e;
    return db->Compact();
  }
  lsm::Status Purge(const std::vector<std::string>& keys, lsm::PurgeReceipt* r) override {
    if (auto e = Injected()) return *e;
    return db->Purge(keys, r);
  }
  void SetBloomEnabled(bool on) override { db->SetBloomEnabled(on); }
  bool BloomEnabled() const override { return db->BloomEnabled(); }
  lsm::Stats GetStats() const override { return db->GetStats(); }

  std::string MustGet(const std::string& k) {
    std::string v;
    lsm::Status s = db->Get(k, &v);
    BOOST_REQUIRE_MESSAGE(s.ok(), "Get(" << k << "): " << s.ToString());
    return v;
  }
  bool Missing(const std::string& k) {
    std::string v;
    return db->Get(k, &v).Is(lsm::Code::kNotFound);
  }
  void MustPut(const std::string& k, const std::string& v) {
    BOOST_REQUIRE(db->Put(k, v).ok());
  }

 private:
  std::optional<lsm::Status> Injected() {
    std::lock_guard l(mu_);
    if (err_.ok()) return std::nullopt;
    return err_;
  }

  testutil::TempDir dir_;
  std::mutex mu_;
  lsm::Status err_;
  int writes_ = 0, flushes_ = 0;

 public:
  std::unique_ptr<lsm::DB> db;
};

struct HttpResponse {
  int status = 0;
  std::map<std::string, std::string> headers;  // lower-case names
  std::string body;
  std::string Header(const std::string& name) const {
    std::string lower;
    for (char c : name) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    auto it = headers.find(lower);
    return it == headers.end() ? std::string() : it->second;
  }
};

// Connect opens a TCP connection to 127.0.0.1:port.
inline int Connect(int port) {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(static_cast<uint16_t>(port));
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
    ::close(fd);
    return -1;
  }
#ifdef SO_NOSIGPIPE
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
  return fd;
}

inline bool SendAll(int fd, const std::string& data) {
  size_t off = 0;
  while (off < data.size()) {
    ssize_t n = ::send(fd, data.data() + off, data.size() - off, 0);
    if (n <= 0) return false;
    off += static_cast<size_t>(n);
  }
  return true;
}

// ClientStream is a blocking socket usable as a Beast SyncReadStream.
struct ClientStream {
  int fd;
  template <class B>
  size_t read_some(const B& buffers, boost::system::error_code& ec) {
    ec = {};
    auto b = *boost::asio::buffer_sequence_begin(buffers);
    ssize_t n = ::recv(fd, b.data(), b.size(), 0);
    if (n == 0) ec = boost::asio::error::eof;
    if (n < 0) ec = boost::system::error_code(errno, boost::system::system_category());
    return n > 0 ? static_cast<size_t>(n) : 0;
  }
  template <class B>
  size_t read_some(const B& buffers) {
    boost::system::error_code ec;
    size_t n = read_some(buffers, ec);
    if (ec) throw boost::system::system_error(ec);
    return n;
  }
};

// ReadResponse reads one response from fd (head = response to a HEAD request).
// It returns status 0 if the connection closed first.
inline HttpResponse ReadResponse(int fd, boost::beast::flat_buffer& buf, bool head = false) {
  namespace http = boost::beast::http;
  ClientStream s{fd};
  http::response_parser<http::string_body> p;
  p.body_limit(boost::none);
  p.skip(head);
  boost::system::error_code ec;
  http::read(s, buf, p, ec);
  HttpResponse r;
  if (ec) return r;
  r.status = static_cast<int>(p.get().result_int());
  for (const auto& f : p.get()) {
    std::string name(f.name_string());
    for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    r.headers[name] = std::string(f.value());
  }
  r.body = p.get().body();
  return r;
}

// Server runs Handler + HttpServer on 127.0.0.1:0 for the lifetime of the object.
class Server {
 public:
  explicit Server(cadicont::Config cfg = {}, cadicont::Store* store = nullptr)
      : store_(store ? store : &own_), handler_(store_, std::move(cfg)), http_(&handler_) {
    BOOST_REQUIRE(http_.Listen("127.0.0.1:0").ok());
    thread_ = std::thread([this] { (void)http_.Serve(); });
  }
  ~Server() {
    http_.Shutdown(std::chrono::seconds(5));
    thread_.join();
  }

  TestStore& store() { return own_; }
  cadicont::HttpServer& http() { return http_; }
  int port() const { return http_.Port(); }

  // Do sends one request on a fresh connection and returns the response.
  HttpResponse Do(const std::string& method, const std::string& target,
                  const std::optional<std::string>& body = std::nullopt,
                  const std::map<std::string, std::string>& headers = {}) {
    int fd = Connect(port());
    BOOST_REQUIRE(fd >= 0);
    std::string req = method + " " + target + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n";
    for (const auto& [k, v] : headers) req += k + ": " + v + "\r\n";
    if (body) req += "Content-Length: " + std::to_string(body->size()) + "\r\n";
    req += "\r\n";
    if (body) req += *body;
    SendAll(fd, req);
    boost::beast::flat_buffer buf;
    HttpResponse r = ReadResponse(fd, buf, method == "HEAD");
    ::close(fd);
    return r;
  }

 private:
  TestStore own_;
  cadicont::Store* store_;
  cadicont::Handler handler_;
  cadicont::HttpServer http_;
  std::thread thread_;
};

// ErrorMessage parses {"error":"..."} and fails the test if the body is not that shape.
inline std::string ErrorMessage(const std::string& body) {
  boost::system::error_code ec;
  auto v = boost::json::parse(body, ec);
  BOOST_REQUIRE_MESSAGE(!ec && v.is_object() && v.as_object().contains("error") &&
                            v.as_object().at("error").is_string(),
                        "expected JSON error body, got " << body);
  return std::string(v.as_object().at("error").as_string());
}

// ExpectError checks status, Content-Type application/json and the exact message.
inline void ExpectError(const HttpResponse& r, int status, const std::string& msg) {
  BOOST_TEST(r.status == status, "status " << r.status << " body " << r.body);
  BOOST_TEST(r.Header("Content-Type") == "application/json");
  if (r.status == status) BOOST_TEST(ErrorMessage(r.body) == msg);
}

inline bool StartsWith(const std::string& s, const std::string& p) { return s.rfind(p, 0) == 0; }

}  // namespace stest
