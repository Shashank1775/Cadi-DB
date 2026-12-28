// Handler implements the CadiCont HTTP API on top of a Store. It is independent of
// the network layer: HttpServer parses requests into Request and writes Response.
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "server/store.h"

namespace cadicont {

// Config configures the handler.
struct Config {
  std::string token;            // "" => auth disabled; else "Authorization: Bearer <token>" (except /health)
  int64_t max_body_bytes = 0;   // max request body; <= 0 => 16 MiB
  std::string version;          // reported by /health; "" => "dev"
  // logger, when set, receives one line per request: "METHOD PATH STATUS DURATION".
  std::function<void(const std::string&)> logger;
};

// Internal limits.
inline constexpr int64_t kDefaultMaxBodyBytes = 16 << 20;
inline constexpr size_t kMaxMGetKeys = 10000;   // POST /v1/mget: more keys => 400 invalid parameter: keys
inline constexpr size_t kMaxPurgeKeys = 10000;  // POST /v1/purge: more keys => 400 invalid parameter: keys
inline constexpr size_t kMaxBatchOps = 100000;  // POST /v1/batch: more ops => 400 invalid parameter: ops
inline constexpr int kDefaultScanLimit = 100;   // GET /v1/scan: limit absent
inline constexpr int kMaxScanLimit = 10000;     // GET /v1/scan: limit clamped to this

struct Request {
  std::string method;
  std::string path;       // percent-decoded path
  std::string raw_query;  // after '?', still encoded
  std::string authorization;
  std::string body;
  bool body_too_large = false;  // the body exceeded max_body_bytes and was not read
};

struct Response {
  int status = 200;
  std::vector<std::pair<std::string, std::string>> headers;  // Content-Type etc.
  std::string body;
  void SetHeader(const std::string& name, const std::string& value);
  std::string Header(const std::string& name) const;
};

class Handler {
 public:
  Handler(Store* store, Config cfg);

  const Config& config() const { return cfg_; }

  // Authorized reports whether the request may proceed: auth is off, the route is
  // GET/HEAD /health, or the bearer token matches (constant-time over SHA-256 digests).
  bool Authorized(const std::string& method, const std::string& path,
                  const std::string& authorization) const;

  // ReadsBody reports whether the route serving method+path consumes the body.
  bool ReadsBody(const std::string& method, const std::string& path) const;

  // Serve handles one request: auth, body limit, routing and logging. For HEAD
  // the response carries the GET body; the network layer sends only its length.
  Response Serve(const Request& req) const;

 private:
  Response Dispatch(const Request& req) const;
  Response Health() const;
  Response KVGet(const Request& req) const;
  Response KVPut(const Request& req) const;
  Response KVDelete(const Request& req) const;
  Response MGet(const Request& req) const;
  Response Batch(const Request& req) const;
  Response Scan(const Request& req) const;
  Response Stats() const;
  Response Flush() const;
  Response Compact() const;
  Response Purge(const Request& req) const;
  Response Bloom(const Request& req) const;

  Store* store_;
  Config cfg_;
  bool auth_on_;
  std::array<uint8_t, 32> token_sum_;
};

// Response helpers (exposed for tests).
Response JsonResponse(int status, std::string body);
Response ErrorResponse(int status, const std::string& msg);
// StatusResponse maps an engine status to (status code, message): kNotFound => 404
// "not found", kEmptyKey => 400, kKeyTooLarge => 400, kValueTooLarge/kBatchTooLarge
// => 413, kClosed => 503, anything else => 500 "internal error: <msg>".
Response StatusResponse(const lsm::Status& s);
// StatsJson encodes lsm::Stats with the field names and order of the API.
std::string StatsJson(const lsm::Stats& s);
// ReceiptJson encodes a PurgeReceipt (snake_case; new_num is null when no table was written).
std::string ReceiptJson(const lsm::PurgeReceipt& r);

}  // namespace cadicont
