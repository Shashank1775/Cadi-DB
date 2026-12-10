// Status is the error type used across the engine. Callers compare codes, never
// message text: s.code() == Code::kNotFound or s.Is(Code::kNotFound).
#pragma once

#include <string>
#include <string_view>
#include <utility>

namespace lsm {

enum class Code {
  kOk = 0,
  kNotFound,       // key does not exist (or is deleted)
  kClosed,         // database closed
  kEmptyKey,       // zero-length key
  kKeyTooLarge,    // key longer than kMaxKeySize
  kValueTooLarge,  // value longer than kMaxValueSize
  kBatchTooLarge,  // encoded batch larger than kMaxBatchBytes
  kCorrupt,        // bad checksum, bad format, unreadable MANIFEST or table
  kLocked,         // directory locked by another process
  kIOError,        // any other I/O failure
  kInvalidArgument,
  kAborted,        // internal: compaction interrupted by Close
};

class Status {
 public:
  Status() = default;

  static Status OK() { return Status(); }
  static Status NotFound(std::string_view detail = {}) { return Status(Code::kNotFound, detail); }
  static Status Closed() { return Status(Code::kClosed, {}); }
  static Status EmptyKey() { return Status(Code::kEmptyKey, {}); }
  static Status KeyTooLarge() { return Status(Code::kKeyTooLarge, {}); }
  static Status ValueTooLarge() { return Status(Code::kValueTooLarge, {}); }
  static Status BatchTooLarge() { return Status(Code::kBatchTooLarge, {}); }
  static Status Corrupt(std::string_view detail = {}) { return Status(Code::kCorrupt, detail); }
  static Status Locked(std::string_view detail = {}) { return Status(Code::kLocked, detail); }
  static Status IOError(std::string_view detail) { return Status(Code::kIOError, detail); }
  static Status InvalidArgument(std::string_view detail) {
    return Status(Code::kInvalidArgument, detail);
  }
  static Status Aborted() { return Status(Code::kAborted, {}); }

  // FromErrno builds an IOError "<what>: <strerror(err)>".
  static Status FromErrno(std::string_view what, int err);

  bool ok() const { return code_ == Code::kOk; }
  Code code() const { return code_; }
  bool Is(Code c) const { return code_ == c; }

  // WithContext keeps the code and prefixes the message: "<ctx>: <message>".
  Status WithContext(std::string_view ctx) const;

  // ToString returns the full message, e.g. "lsm: corruption: manifest: bad json".
  const std::string& ToString() const { return msg_; }

 private:
  Status(Code code, std::string_view detail);

  Code code_ = Code::kOk;
  std::string msg_;
};

}  // namespace lsm
