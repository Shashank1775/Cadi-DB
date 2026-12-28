// Batch and the small option helpers.

#include <algorithm>
#include <cctype>

#include "lsm/coding.h"
#include "lsm/db.h"

namespace lsm {

std::string SyncModeName(SyncMode m) {
  switch (m) {
    case SyncMode::kAlways:
      return "always";
    case SyncMode::kInterval:
      return "interval";
    case SyncMode::kNever:
      return "never";
  }
  return "SyncMode(" + std::to_string(static_cast<int>(m)) + ")";
}

Status ParseSyncMode(std::string_view s, SyncMode* out) {
  std::string t(s);
  auto not_space = [](unsigned char c) { return !std::isspace(c); };
  t.erase(t.begin(), std::find_if(t.begin(), t.end(), not_space));
  t.erase(std::find_if(t.rbegin(), t.rend(), not_space).base(), t.end());
  std::transform(t.begin(), t.end(), t.begin(), [](unsigned char c) { return std::tolower(c); });
  if (t.empty() || t == "always") {
    *out = SyncMode::kAlways;
  } else if (t == "interval") {
    *out = SyncMode::kInterval;
  } else if (t == "never") {
    *out = SyncMode::kNever;
  } else {
    return Status::InvalidArgument("lsm: invalid sync mode \"" + std::string(s) +
                                   "\" (want always, interval or never)");
  }
  return Status::OK();
}

void Batch::Put(std::string_view key, std::string_view value) {
  AppendEntry(&data_, kKindPut, key, value);
  ops_++;
  puts_++;
}

void Batch::Delete(std::string_view key) {
  AppendEntry(&data_, kKindDelete, key, {});
  ops_++;
  deletes_++;
}

void Batch::PurgeMark(std::string_view key) {
  AppendEntry(&data_, kKindPurge, key, {});
  ops_++;
}

void Batch::Reset() {
  data_.clear();
  ops_ = puts_ = deletes_ = 0;
}

namespace {

Status ValidateKV(std::string_view key, std::string_view value) {
  if (key.empty()) return Status::EmptyKey();
  if (key.size() > kMaxKeySize) return Status::KeyTooLarge();
  if (value.size() > kMaxValueSize) return Status::ValueTooLarge();
  return Status::OK();
}

}  // namespace

Status Batch::Validate() const {
  const char* p = data_.data();
  const char* end = p + data_.size();
  DecodedEntry e;
  while (p < end) {
    if (!DecodeEntry(&p, end, &e)) return Status::Corrupt("malformed batch encoding");
    Status s = ValidateKV(e.key, e.value);
    if (!s.ok()) return s;
  }
  if (data_.size() > kMaxBatchBytes) return Status::BatchTooLarge();
  return Status::OK();
}

}  // namespace lsm
