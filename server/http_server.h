// HttpServer serves a Handler over HTTP/1.1 with keep-alive. Each connection runs on
// its own thread; requests are parsed with Boost.Beast.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include "lsm/status.h"
#include "server/handler.h"

namespace cadicont {

struct HttpServerOptions {
  std::chrono::milliseconds read_header_timeout{10000};  // first byte to end of headers
  std::chrono::milliseconds idle_timeout{120000};        // keep-alive wait for the next request
  // error_log, when set, receives connection-level errors (accept failures and such).
  std::function<void(const std::string&)> error_log;
};

class HttpServer {
 public:
  HttpServer(const Handler* handler, HttpServerOptions opts = {});
  ~HttpServer();  // Shutdown(0) if still running

  HttpServer(const HttpServer&) = delete;
  HttpServer& operator=(const HttpServer&) = delete;

  // Listen binds addr ("host:port", ":port" for all interfaces, "[::1]:0", port 0 for
  // any free port).
  lsm::Status Listen(const std::string& addr);

  // Addr returns the bound address as "host:port" (e.g. "[::]:7070", "127.0.0.1:5000").
  std::string Addr() const { return bound_; }
  int Port() const { return port_; }

  // Serve accepts connections until Shutdown. It returns OK after Shutdown.
  lsm::Status Serve();

  // Shutdown stops accepting, closes idle connections, waits up to grace for active
  // requests to finish, then forcibly closes what is left and waits for the
  // connection threads to exit. It returns false if the grace period ran out.
  bool Shutdown(std::chrono::milliseconds grace);

 private:
  struct Conn {
    int fd;
    bool idle;
  };
  void HandleConn(int fd, uint64_t id);
  // BeginIdle marks a connection idle; it returns false if the server is shutting down.
  bool BeginIdle(uint64_t id);
  void EndIdle(uint64_t id);
  void LogError(const std::string& msg) const;

  const Handler* handler_;
  HttpServerOptions opts_;
  int listen_fd_ = -1;
  int wake_pipe_[2] = {-1, -1};
  std::string bound_;
  int port_ = 0;

  std::mutex mu_;
  std::condition_variable cv_;
  bool shutting_down_ = false;
  bool serving_ = false;
  std::map<uint64_t, Conn> conns_;
  uint64_t next_id_ = 0;
  int threads_ = 0;
};

}  // namespace cadicont
