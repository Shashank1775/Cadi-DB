// The cadicont server command, with its environment and I/O injected for tests.
#pragma once

#include <chrono>
#include <functional>
#include <ostream>
#include <string>
#include <vector>

#include "lsm/db.h"
#include "server/handler.h"

namespace cadicont {

// kVersion is reported by -version and /health. Set at build time with
// -DCADICONT_VERSION=<v> (CMake option of the same name).
extern const char* const kVersion;

// AppConfig holds the effective, validated settings.
struct AppConfig {
  std::string addr, data, token;
  lsm::SyncMode sync_mode = lsm::SyncMode::kAlways;
  std::chrono::nanoseconds sync_interval{0};
  int memtable_mb = 0;
  int bloom_bits = 0;
  int fanout = 0;
  int max_body_mb = 0;
  bool healthcheck = false;
  bool show_version = false;
};

using Getenv = std::function<std::string(const std::string&)>;

enum class ParseResult { kOk, kHelp, kError };

// ParseConfig parses args with defaults taken from getenv (CADICONT_* variables) and
// validates the result. On kError, *err holds the message.
ParseResult ParseConfig(const std::vector<std::string>& args, const Getenv& getenv,
                        std::ostream& stderr_out, AppConfig* cfg, std::string* err);

// LsmOptions maps the configuration onto engine options (-bloom-bits 0 disables filters).
lsm::Options LsmOptions(const AppConfig& c, lsm::Logger logger);

// ServerConfig maps the configuration onto handler options.
Config ServerConfig(const AppConfig& c, std::function<void(const std::string&)> logger);

// HealthUrl returns the /health URL that a probe of addr should use. Wildcard listen
// hosts are probed through 127.0.0.1. Returns false if addr is not host:port.
bool HealthUrl(const std::string& addr, std::string* url);

// RunHealthcheck probes the server listening on addr: 0 if /health answers 200, else 1.
int RunHealthcheck(const std::string& addr, std::chrono::milliseconds timeout);

// Run opens the database, serves HTTP until stop() returns true (polled), then shuts
// down gracefully and closes the database. ready, if set, is called with the bound
// address once the server is accepting connections. Returns the exit code.
int Run(const AppConfig& cfg, std::function<void(const std::string&)> log,
        const std::function<bool()>& stop, const std::function<void(const std::string&)>& ready);

// RealMain is main with its environment and I/O injected; it returns the exit code.
int RealMain(const std::vector<std::string>& args, const Getenv& getenv, std::ostream& out,
             std::ostream& err, const std::function<bool()>& stop);

// MakeLogger returns a thread-safe logger writing "YYYY/MM/DD HH:MM:SS msg" lines to os.
std::function<void(const std::string&)> MakeLogger(std::ostream& os);

}  // namespace cadicont
