#include "lsm/status.h"

#include <cstring>

namespace lsm {

namespace {

const char* BaseMessage(Code c) {
  switch (c) {
    case Code::kOk:
      return "";
    case Code::kNotFound:
      return "lsm: not found";
    case Code::kClosed:
      return "lsm: database closed";
    case Code::kEmptyKey:
      return "lsm: empty key";
    case Code::kKeyTooLarge:
      return "lsm: key too large";
    case Code::kValueTooLarge:
      return "lsm: value too large";
    case Code::kBatchTooLarge:
      return "lsm: batch too large";
    case Code::kCorrupt:
      return "lsm: corruption";
    case Code::kLocked:
      return "lsm: database directory locked by another process";
    case Code::kAborted:
      return "lsm: compaction aborted";
    case Code::kIOError:
    case Code::kInvalidArgument:
      return "";
  }
  return "";
}

}  // namespace

Status::Status(Code code, std::string_view detail) : code_(code) {
  msg_ = BaseMessage(code);
  if (!detail.empty()) {
    if (!msg_.empty()) msg_ += ": ";
    msg_ += detail;
  }
}

Status Status::FromErrno(std::string_view what, int err) {
  std::string m(what);
  m += ": ";
  m += std::strerror(err);
  return Status(Code::kIOError, m);
}

Status Status::WithContext(std::string_view ctx) const {
  if (ok()) return *this;
  Status s = *this;
  std::string m(ctx);
  m += ": ";
  m += msg_;
  s.msg_ = std::move(m);
  return s;
}

}  // namespace lsm
