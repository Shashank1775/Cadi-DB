#include "server/http_server.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <ctime>

#include <boost/asio/buffer.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>

#include "server/util.h"

namespace cadicont {

namespace http = boost::beast::http;
using boost::system::error_code;
using Clock = std::chrono::steady_clock;

namespace {

// FdStream is a blocking socket with a per-operation deadline, usable as a Beast
// SyncReadStream/SyncWriteStream. Reads fail with timed_out once the deadline passes.
class FdStream {
 public:
  explicit FdStream(int fd) : fd_(fd) {}

  void SetReadDeadline(Clock::time_point t) { deadline_ = t; }
  void ClearReadDeadline() { deadline_ = Clock::time_point::max(); }

  template <class MutableBufferSequence>
  size_t read_some(const MutableBufferSequence& buffers, error_code& ec) {
    ec = {};
    for (auto it = boost::asio::buffer_sequence_begin(buffers);
         it != boost::asio::buffer_sequence_end(buffers); ++it) {
      boost::asio::mutable_buffer b = *it;
      if (b.size() == 0) continue;
      if (!WaitReadable(ec)) return 0;
      for (;;) {
        ssize_t n = ::recv(fd_, b.data(), b.size(), 0);
        if (n > 0) return static_cast<size_t>(n);
        if (n == 0) {
          ec = boost::asio::error::eof;
          return 0;
        }
        if (errno == EINTR) continue;
        ec = error_code(errno, boost::system::system_category());
        return 0;
      }
    }
    return 0;
  }

  template <class MutableBufferSequence>
  size_t read_some(const MutableBufferSequence& buffers) {
    error_code ec;
    size_t n = read_some(buffers, ec);
    if (ec) throw boost::system::system_error(ec);
    return n;
  }

  template <class ConstBufferSequence>
  size_t write_some(const ConstBufferSequence& buffers, error_code& ec) {
    ec = {};
    size_t total = 0;
    for (auto it = boost::asio::buffer_sequence_begin(buffers);
         it != boost::asio::buffer_sequence_end(buffers); ++it) {
      boost::asio::const_buffer b = *it;
      if (!WriteAll(static_cast<const char*>(b.data()), b.size(), ec)) return total;
      total += b.size();
    }
    return total;
  }

  template <class ConstBufferSequence>
  size_t write_some(const ConstBufferSequence& buffers) {
    error_code ec;
    size_t n = write_some(buffers, ec);
    if (ec) throw boost::system::system_error(ec);
    return n;
  }

  bool WriteAll(const char* p, size_t n, error_code& ec) {
    while (n > 0) {
      ssize_t w = ::send(fd_, p, n, kSendFlags);
      if (w < 0) {
        if (errno == EINTR) continue;
        ec = error_code(errno, boost::system::system_category());
        return false;
      }
      p += w;
      n -= static_cast<size_t>(w);
    }
    return true;
  }

  // WaitReadable waits until the socket is readable or the deadline passes.
  bool WaitReadable(error_code& ec) {
    for (;;) {
      int timeout = -1;
      if (deadline_ != Clock::time_point::max()) {
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline_ - Clock::now());
        if (left.count() <= 0) {
          ec = boost::asio::error::timed_out;
          return false;
        }
        timeout = static_cast<int>(std::min<int64_t>(left.count() + 1, INT32_MAX));
      }
      pollfd p{fd_, POLLIN, 0};
      int r = ::poll(&p, 1, timeout);
      if (r > 0) return true;
      if (r == 0) continue;  // re-check the deadline
      if (errno == EINTR) continue;
      ec = error_code(errno, boost::system::system_category());
      return false;
    }
  }

 private:
#ifdef MSG_NOSIGNAL
  static constexpr int kSendFlags = MSG_NOSIGNAL;
#else
  static constexpr int kSendFlags = 0;
#endif
  int fd_;
  Clock::time_point deadline_ = Clock::time_point::max();
};

std::string HttpDate() {
  char buf[64];
  std::time_t t = std::time(nullptr);
  std::tm tm;
  gmtime_r(&t, &tm);
  std::strftime(buf, sizeof buf, "%a, %d %b %Y %H:%M:%S GMT", &tm);
  return buf;
}

const char* Reason(int status) {
  switch (status) {
    case 100: return "Continue";
    case 200: return "OK";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 413: return "Request Entity Too Large";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 503: return "Service Unavailable";
    default: return "Unknown";
  }
}

// SerializeResponse writes the status line, headers and (unless head) the body.
std::string SerializeResponse(const Response& r, bool head, bool close, unsigned version) {
  std::string out;
  out.reserve(160 + (head ? 0 : r.body.size()));
  out += version == 10 ? "HTTP/1.0 " : "HTTP/1.1 ";
  out += std::to_string(r.status);
  out += ' ';
  out += Reason(r.status);
  out += "\r\n";
  for (const auto& [k, v] : r.headers) {
    out += k;
    out += ": ";
    out += v;
    out += "\r\n";
  }
  if (r.status != 204 && r.status != 304 && r.status >= 200) {
    out += "Content-Length: ";
    out += std::to_string(r.body.size());
    out += "\r\n";
  }
  out += "Date: ";
  out += HttpDate();
  out += "\r\n";
  if (close) {
    out += "Connection: close\r\n";
  } else if (version == 10) {
    out += "Connection: keep-alive\r\n";
  }
  out += "\r\n";
  if (!head && r.status != 204) out += r.body;
  return out;
}

// PlainError is the plain-text reply to a request that cannot be parsed.
std::string PlainError(int status) {
  std::string body = std::to_string(status) + " " + Reason(status);
  return "HTTP/1.1 " + body +
         "\r\nContent-Type: text/plain; charset=utf-8\r\nConnection: close\r\n\r\n" + body;
}

// SplitTarget splits a request target into a decoded path and the raw query.
bool SplitTarget(std::string_view target, std::string* path, std::string* query) {
  // Absolute form: http://host/path?query
  for (std::string_view scheme : {"http://", "https://"}) {
    if (target.size() >= scheme.size() &&
        strncasecmp(target.data(), scheme.data(), scheme.size()) == 0) {
      target.remove_prefix(scheme.size());
      size_t slash = target.find_first_of("/?");
      target = slash == std::string_view::npos ? std::string_view("/") : target.substr(slash);
      break;
    }
  }
  if (target.empty() || target[0] != '/') return false;
  size_t q = target.find('?');
  std::string_view raw_path = target.substr(0, q);
  *query = q == std::string_view::npos ? std::string() : std::string(target.substr(q + 1));
  size_t hash = query->find('#');
  if (hash != std::string::npos) query->resize(hash);
  return PathUnescape(raw_path, path);
}

}  // namespace

HttpServer::HttpServer(const Handler* handler, HttpServerOptions opts)
    : handler_(handler), opts_(std::move(opts)) {}

HttpServer::~HttpServer() {
  bool running;
  {
    std::lock_guard l(mu_);
    running = !shutting_down_ && (listen_fd_ >= 0 || threads_ > 0);
  }
  if (running) Shutdown(std::chrono::milliseconds(0));
  if (listen_fd_ >= 0) ::close(listen_fd_);
  for (int fd : wake_pipe_) {
    if (fd >= 0) ::close(fd);
  }
}

void HttpServer::LogError(const std::string& msg) const {
  if (opts_.error_log) opts_.error_log(msg);
}

lsm::Status HttpServer::Listen(const std::string& addr) {
  size_t colon = addr.rfind(':');
  if (colon == std::string::npos) {
    return lsm::Status::InvalidArgument("listen tcp " + addr + ": address " + addr + ": missing port in address");
  }
  std::string host = addr.substr(0, colon), port = addr.substr(colon + 1);
  if (host.size() >= 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
  if (port.empty()) port = "0";

  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE | AI_NUMERICSERV;
  addrinfo* res = nullptr;
  bool wildcard = host.empty();
  int rc = getaddrinfo(wildcard ? "::" : host.c_str(), port.c_str(), &hints, &res);
  if (rc != 0 && wildcard) rc = getaddrinfo("0.0.0.0", port.c_str(), &hints, &res);
  if (rc != 0) return lsm::Status::InvalidArgument("listen tcp " + addr + ": " + gai_strerror(rc));

  int last_err = 0;
  for (addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
    int fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd < 0) {
      last_err = errno;
      continue;
    }
    int one = 1, zero = 0;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (ai->ai_family == AF_INET6 && wildcard) {
      setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);  // dual stack
    }
    if (::bind(fd, ai->ai_addr, ai->ai_addrlen) == 0 && ::listen(fd, 1024) == 0) {
      fcntl(fd, F_SETFD, FD_CLOEXEC);
      listen_fd_ = fd;
      break;
    }
    last_err = errno;
    ::close(fd);
  }
  freeaddrinfo(res);
  if (listen_fd_ < 0) return lsm::Status::FromErrno("listen tcp " + addr, last_err);

  sockaddr_storage ss{};
  socklen_t len = sizeof ss;
  getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&ss), &len);
  char buf[INET6_ADDRSTRLEN] = {0};
  if (ss.ss_family == AF_INET6) {
    auto* a = reinterpret_cast<sockaddr_in6*>(&ss);
    inet_ntop(AF_INET6, &a->sin6_addr, buf, sizeof buf);
    port_ = ntohs(a->sin6_port);
    bound_ = "[" + std::string(buf) + "]:" + std::to_string(port_);
  } else {
    auto* a = reinterpret_cast<sockaddr_in*>(&ss);
    inet_ntop(AF_INET, &a->sin_addr, buf, sizeof buf);
    port_ = ntohs(a->sin_port);
    bound_ = std::string(buf) + ":" + std::to_string(port_);
  }
  if (::pipe(wake_pipe_) != 0) return lsm::Status::FromErrno("pipe", errno);
  return lsm::Status::OK();
}

lsm::Status HttpServer::Serve() {
  {
    std::lock_guard l(mu_);
    if (listen_fd_ < 0) return lsm::Status::InvalidArgument("http: Serve called before Listen");
    if (shutting_down_) return lsm::Status::OK();
    serving_ = true;
  }
  for (;;) {
    pollfd fds[2] = {{listen_fd_, POLLIN, 0}, {wake_pipe_[0], POLLIN, 0}};
    int r = ::poll(fds, 2, -1);
    if (r < 0) {
      if (errno == EINTR) continue;
      LogError(std::string("http: poll: ") + std::strerror(errno));
      continue;
    }
    if (fds[1].revents != 0) break;
    if ((fds[0].revents & POLLIN) == 0) continue;
    int fd = ::accept(listen_fd_, nullptr, nullptr);
    if (fd < 0) {
      if (errno == EINTR || errno == ECONNABORTED || errno == EAGAIN) continue;
      LogError(std::string("http: Accept error: ") + std::strerror(errno));
      if (errno == EMFILE || errno == ENFILE) std::this_thread::sleep_for(std::chrono::milliseconds(50));
      continue;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    uint64_t id;
    {
      std::lock_guard l(mu_);
      if (shutting_down_) {
        ::close(fd);
        break;
      }
      id = next_id_++;
      conns_[id] = Conn{fd, false};
      threads_++;
    }
    std::thread([this, fd, id] { HandleConn(fd, id); }).detach();
  }
  std::lock_guard l(mu_);
  serving_ = false;
  cv_.notify_all();
  return lsm::Status::OK();
}

bool HttpServer::BeginIdle(uint64_t id) {
  std::lock_guard l(mu_);
  if (shutting_down_) return false;
  conns_[id].idle = true;
  return true;
}

void HttpServer::EndIdle(uint64_t id) {
  std::lock_guard l(mu_);
  conns_[id].idle = false;
}

void HttpServer::HandleConn(int fd, uint64_t id) {
  FdStream stream(fd);
  boost::beast::flat_buffer buf;
  const int64_t max_body = handler_->config().max_body_bytes;

  for (;;) {
    // Wait for the next request (keep-alive idle period).
    if (!BeginIdle(id)) break;
    error_code ec;
    if (buf.size() == 0) {
      stream.SetReadDeadline(Clock::now() + opts_.idle_timeout);
      bool readable = stream.WaitReadable(ec);
      EndIdle(id);
      if (!readable) break;
    } else {
      EndIdle(id);
    }

    stream.SetReadDeadline(Clock::now() + opts_.read_header_timeout);
    http::request_parser<http::empty_body> hp;
    hp.header_limit(1 << 20);
    hp.body_limit(boost::none);
    http::read_header(stream, buf, hp, ec);
    if (ec) {
      if (ec == http::error::end_of_stream || ec == boost::asio::error::eof ||
          ec == boost::asio::error::connection_reset) {
        break;
      }
      std::string reply = ec == boost::asio::error::timed_out ? std::string()
                          : ec == http::error::header_limit ? PlainError(431)
                                                            : PlainError(400);
      if (!reply.empty()) stream.WriteAll(reply.data(), reply.size(), ec);
      break;
    }
    stream.ClearReadDeadline();

    auto& hdr = hp.get();
    Request req;
    req.method = std::string(hdr.method_string());
    if (!SplitTarget(hdr.target(), &req.path, &req.raw_query)) {
      std::string reply = PlainError(400);
      stream.WriteAll(reply.data(), reply.size(), ec);
      break;
    }
    req.authorization = std::string(hdr[http::field::authorization]);
    const unsigned version = hdr.version();
    bool keep_alive = hp.keep_alive();
    const bool head = req.method == "HEAD";

    bool has_body = hp.chunked() || (hp.content_length() && *hp.content_length() > 0);
    bool authorized = handler_->Authorized(req.method, req.path, req.authorization);
    if (has_body && !authorized) {
      keep_alive = false;  // leave the body unread
    } else if (has_body) {
      bool too_big = hp.content_length() && *hp.content_length() > static_cast<uint64_t>(max_body);
      if (too_big) {
        req.body_too_large = true;
        keep_alive = false;
      } else {
        auto expect = hdr[http::field::expect];
        if (version >= 11 && strncasecmp(expect.data(), "100-continue", expect.size()) == 0 &&
            expect.size() == 12) {
          static constexpr char kContinue[] = "HTTP/1.1 100 Continue\r\n\r\n";
          if (!stream.WriteAll(kContinue, sizeof kContinue - 1, ec)) break;
        }
        http::request_parser<http::string_body> bp(std::move(hp));
        bp.body_limit(static_cast<uint64_t>(max_body));
        stream.SetReadDeadline(Clock::time_point::max());
        http::read(stream, buf, bp, ec);
        if (ec == http::error::body_limit) {
          req.body_too_large = true;
          keep_alive = false;
        } else if (ec) {
          break;  // client went away or sent a malformed body
        } else {
          req.body = std::move(bp.get().body());
        }
      }
    }
    if (req.body_too_large && !handler_->ReadsBody(req.method, req.path)) {
      req.body_too_large = false;  // routes that ignore the body never fail on its size
    }

    Response resp = handler_->Serve(req);
    {
      std::lock_guard l(mu_);
      if (shutting_down_) keep_alive = false;
    }
    std::string out = SerializeResponse(resp, head, !keep_alive, version);
    if (!stream.WriteAll(out.data(), out.size(), ec) || !keep_alive) break;
  }

  ::shutdown(fd, SHUT_WR);
  ::close(fd);
  std::lock_guard l(mu_);
  conns_.erase(id);
  threads_--;
  cv_.notify_all();
}

bool HttpServer::Shutdown(std::chrono::milliseconds grace) {
  {
    std::lock_guard l(mu_);
    if (!shutting_down_) {
      shutting_down_ = true;
      if (wake_pipe_[1] >= 0) {
        char c = 0;
        (void)!::write(wake_pipe_[1], &c, 1);
      }
      for (auto& [id, c] : conns_) {
        if (c.idle) ::shutdown(c.fd, SHUT_RD);
      }
    }
  }
  std::unique_lock l(mu_);
  bool clean = cv_.wait_for(l, grace, [&] { return threads_ == 0 && !serving_; });
  if (!clean) {
    for (auto& [id, c] : conns_) ::shutdown(c.fd, SHUT_RDWR);
  }
  cv_.wait(l, [&] { return threads_ == 0 && !serving_; });
  if (listen_fd_ >= 0) {
    ::close(listen_fd_);
    listen_fd_ = -1;
  }
  return clean;
}

}  // namespace cadicont
