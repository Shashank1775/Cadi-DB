// Shared helpers for the unit tests.
#pragma once

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "lsm/db.h"
#include "lsm/file.h"

namespace testutil {

// TempDir creates a fresh directory and removes it (recursively) when destroyed.
class TempDir {
 public:
  TempDir() {
    const char* base = std::getenv("TMPDIR");
    std::string tmpl = std::string(base && *base ? base : "/tmp") + "/cadicont-test-XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    if (mkdtemp(buf.data()) == nullptr) std::abort();
    path_ = buf.data();
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  const std::string& path() const { return path_; }
  std::string Sub(const std::string& name) const { return path_ + "/" + name; }

 private:
  std::string path_;
};

inline std::string ReadFile(const std::string& path) {
  std::string s;
  (void)lsm::ReadFileToString(path, &s);
  return s;
}

inline void WriteFile(const std::string& path, const std::string& data) {
  (void)lsm::WriteStringToFile(path, data);
}

inline int CountFiles(const std::string& dir, const std::string& suffix) {
  int n = 0;
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    std::string name = e.path().filename().string();
    if (name.size() >= suffix.size() &&
        name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
      n++;
    }
  }
  return n;
}

inline std::vector<std::string> Glob(const std::string& dir, const std::string& suffix) {
  std::vector<std::string> out;
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    std::string name = e.path().filename().string();
    if (name.size() >= suffix.size() &&
        name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
      out.push_back(e.path().string());
    }
  }
  return out;
}

// WaitFor polls cond every 10ms for up to timeout and returns its last value.
inline bool WaitFor(const std::function<bool()>& cond,
                    std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
  auto deadline = std::chrono::steady_clock::now() + timeout;
  for (;;) {
    if (cond()) return true;
    if (std::chrono::steady_clock::now() > deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

// Fmt is a small printf-style formatter for building keys.
template <typename... Args>
std::string Fmt(const char* fmt, Args... args) {
  char buf[256];
  std::snprintf(buf, sizeof buf, fmt, args...);
  return buf;
}

// OpenDB opens dir and aborts the test on failure.
inline std::unique_ptr<lsm::DB> OpenDB(const std::string& dir, const lsm::Options& opts = {}) {
  std::unique_ptr<lsm::DB> db;
  lsm::Status s = lsm::DB::Open(dir, opts, &db);
  if (!s.ok()) {
    std::fprintf(stderr, "Open(%s): %s\n", dir.c_str(), s.ToString().c_str());
    std::abort();
  }
  return db;
}

}  // namespace testutil
