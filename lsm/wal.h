// Write-ahead log: one record per batch, framed as crc:u32 | len:u32 | payload.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "lsm/file.h"
#include "lsm/status.h"

namespace lsm {

inline constexpr size_t kWalHeaderSize = 8;

// WalWriter appends batch records to one WAL file. Not safe for concurrent use.
class WalWriter {
 public:
  // Create creates (truncating) WAL file num in dir and makes its directory entry
  // durable.
  static Status Create(const std::string& dir, uint64_t num, std::unique_ptr<WalWriter>* out,
                       bool sync_dir = true);

  // AddRecord buffers one record and stores the number of bytes added in *n. The
  // payload must be non-empty and at most kMaxBatchBytes. Call Flush to write it.
  Status AddRecord(std::string_view payload, size_t* n);
  Status Flush() { return file_->Flush(); }  // buffered records -> file (no fsync)
  Status Sync() { return file_->Sync(); }    // fsync; does not flush
  Status Close() { return file_->Close(); }  // flush + close, no fsync
  int fd() const { return file_->fd(); }
  uint64_t num() const { return num_; }

 private:
  WalWriter(uint64_t num, std::unique_ptr<WritableFile> f) : num_(num), file_(std::move(f)) {}
  uint64_t num_;
  std::unique_ptr<WritableFile> file_;
};

// ReplayWal calls fn with each intact record payload in file order and stores how
// many were delivered in *count. A torn or corrupt tail ends replay without error
// (see docs/FORMAT.md). Only I/O failures and errors returned by fn are reported.
Status ReplayWal(const std::string& path, const std::function<Status(std::string_view)>& fn,
                 int* count);

}  // namespace lsm
