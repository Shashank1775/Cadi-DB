#include "tools/common/http_client.h"

#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include <boost/asio/buffer.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>

namespace cadicont {

namespace http = boost::beast::http;

struct HttpClient::Buffer {
  boost::beast::flat_buffer b;
};

namespace {

struct Stream {
  int fd;
  std::chrono::milliseconds timeout;
  template <class B>
  size_t read_some(const B& buffers, boost::system::error_code& ec) {
    ec = {};
    auto b = *boost::asio::buffer_sequence_begin(buffers);
    pollfd p{fd, POLLIN, 0};
    for (;;) {
      int r = ::poll(&p, 1, static_cast<int>(timeout.count()));
      if (r > 0) break;
      if (r == 0) {
        ec = boost::asio::error::timed_out;
        return 0;
      }
      if (errno != EINTR) {
        ec = boost::system::error_code(errno, boost::system::system_category());
        return 0;
      }
    }
    ssize_t n;
    do {
      n = ::recv(fd, b.data(), b.size(), 0);
    } while (n < 0 && errno == EINTR);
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

}  // namespace

bool ParseHttpUrl(const std::string& url, std::string* host, std::string* port, std::string* path) {
  const std::string scheme = "http://";
  if (url.compare(0, scheme.size(), scheme) != 0) return false;
  std::string rest = url.substr(scheme.size());
  size_t slash = rest.find('/');
  std::string authority = rest.substr(0, slash);
  *path = slash == std::string::npos ? "/" : rest.substr(slash);
  if (authority.empty()) return false;
  if (authority[0] == '[') {
    size_t close = authority.find(']');
    if (close == std::string::npos) return false;
    *host = authority.substr(1, close - 1);
    std::string after = authority.substr(close + 1);
    *port = after.size() > 1 && after[0] == ':' ? after.substr(1) : "80";
  } else {
    size_t colon = authority.rfind(':');
    *host = authority.substr(0, colon);
    *port = colon == std::string::npos ? "80" : authority.substr(colon + 1);
  }
  return !host->empty() && !port->empty();
}

HttpClient::HttpClient(std::string host, std::string port, std::chrono::milliseconds timeout)
    : host_(std::move(host)), port_(std::move(port)), timeout_(timeout), buf_(std::make_unique<Buffer>()) {}

HttpClient::~HttpClient() { Close(); }

void HttpClient::Close() {
  if (fd_ >= 0) ::close(fd_);
  fd_ = -1;
  buf_->b.clear();
}

lsm::Status HttpClient::Connect() {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* res = nullptr;
  int rc = getaddrinfo(host_.c_str(), port_.c_str(), &hints, &res);
  if (rc != 0) return lsm::Status::IOError("dial " + host_ + ":" + port_ + ": " + gai_strerror(rc));
  int err = 0;
  for (addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
    int fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd < 0) {
      err = errno;
      continue;
    }
    if (::connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
      int one = 1;
      setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
      setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
      fd_ = fd;
      break;
    }
    err = errno;
    ::close(fd);
  }
  freeaddrinfo(res);
  if (fd_ < 0) return lsm::Status::FromErrno("dial " + host_ + ":" + port_, err);
  buf_->b.clear();
  return lsm::Status::OK();
}

lsm::Status HttpClient::RoundTrip(const std::string& req, bool head, HttpResult* out) {
  size_t off = 0;
  while (off < req.size()) {
#ifdef MSG_NOSIGNAL
    ssize_t n = ::send(fd_, req.data() + off, req.size() - off, MSG_NOSIGNAL);
#else
    ssize_t n = ::send(fd_, req.data() + off, req.size() - off, 0);
#endif
    if (n < 0) {
      if (errno == EINTR) continue;
      return lsm::Status::FromErrno("write", errno);
    }
    off += static_cast<size_t>(n);
  }
  Stream s{fd_, timeout_};
  http::response_parser<http::string_body> p;
  p.body_limit(boost::none);
  p.skip(head);
  boost::system::error_code ec;
  http::read(s, buf_->b, p, ec);
  if (ec) return lsm::Status::IOError("read response: " + ec.message());
  out->status = static_cast<int>(p.get().result_int());
  out->body = std::move(p.get().body());
  if (!p.keep_alive()) Close();
  return lsm::Status::OK();
}

lsm::Status HttpClient::Do(const std::string& method, const std::string& target, const std::string* body,
                           const std::map<std::string, std::string>& headers, HttpResult* out) {
  std::string req = method + " " + target + " HTTP/1.1\r\nHost: " + host_ + ":" + port_ + "\r\n";
  for (const auto& [k, v] : headers) req += k + ": " + v + "\r\n";
  if (body != nullptr) req += "Content-Length: " + std::to_string(body->size()) + "\r\n";
  req += "\r\n";
  if (body != nullptr) req += *body;
  bool reused = fd_ >= 0;
  if (!reused) {
    lsm::Status s = Connect();
    if (!s.ok()) return s;
  }
  lsm::Status s = RoundTrip(req, method == "HEAD", out);
  if (!s.ok() && reused) {
    // The server may have closed an idle connection; retry once on a new one.
    Close();
    s = Connect();
    if (s.ok()) s = RoundTrip(req, method == "HEAD", out);
  }
  if (!s.ok()) Close();
  return s;
}

}  // namespace cadicont
