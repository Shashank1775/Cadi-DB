// HttpClient is a minimal blocking HTTP/1.1 client with one keep-alive connection,
// used by cadibench and by "cadicont -healthcheck".
#pragma once

#include <chrono>
#include <map>
#include <memory>
#include <string>

#include "lsm/status.h"

namespace cadicont {

struct HttpResult {
  int status = 0;
  std::string body;
};

// ParseHttpUrl splits "http://host:port/path" into host, port and path ("/" if empty).
bool ParseHttpUrl(const std::string& url, std::string* host, std::string* port, std::string* path);

class HttpClient {
 public:
  // host may be a name, an IPv4 address or a bracket-free IPv6 address.
  HttpClient(std::string host, std::string port, std::chrono::milliseconds timeout);
  ~HttpClient();

  // Do sends one request (reconnecting once if a kept-alive connection was closed)
  // and reads the whole response.
  lsm::Status Do(const std::string& method, const std::string& target, const std::string* body,
                 const std::map<std::string, std::string>& headers, HttpResult* out);
  void Close();

 private:
  lsm::Status Connect();
  lsm::Status RoundTrip(const std::string& req, bool head, HttpResult* out);

  std::string host_, port_;
  std::chrono::milliseconds timeout_;
  int fd_ = -1;
  struct Buffer;
  std::unique_ptr<Buffer> buf_;
};

}  // namespace cadicont
