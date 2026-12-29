// Thin POSIX file helpers used by the engine: buffered appends, positional reads,
// durable syncs, directory listing and the directory lock.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/status.h"

namespace lsm {

// File names and numbering (see docs/FORMAT.md).
inline constexpr const char* kManifestFileName = "MANIFEST";
inline constexpr const char* kManifestTmpFileName = "MANIFEST.tmp";
inline constexpr const char* kLockFileName = "LOCK";
inline constexpr const char* kWalExt = ".log";
inline constexpr const char* kSstExt = ".sst";

// JoinPath joins a directory and a file name with '/'.
std::string JoinPath(const std::string& dir, std::string_view name);

// MakeFileName returns dir/NNNNNN<ext> (%06d; more digits when larger).
std::string MakeFileName(const std::string& dir, uint64_t num, const char* ext);
inline std::string WalFileName(const std::string& dir, uint64_t num) {
  return MakeFileName(dir, num, kWalExt);
}
inline std::string SstFileName(const std::string& dir, uint64_t num) {
  return MakeFileName(dir, num, kSstExt);
}

// ParseFileName parses a bare name like "000042.sst". It returns false unless the
// extension is ".log" or ".sst" and the stem is a decimal uint64.
bool ParseFileName(std::string_view name, uint64_t* num, std::string* ext);

// SyncFd makes a file's data durable. On macOS this is fcntl(F_FULLFSYNC), which
// flushes the drive's write cache (plain fsync does not); elsewhere it is fsync.
Status SyncFd(int fd, std::string_view what);

// SyncDir fsyncs a directory so that created, renamed and removed entries survive.
Status SyncDir(const std::string& dir);

Status CreateDirAll(const std::string& dir);
Status ListDir(const std::string& dir, std::vector<std::string>* names);
Status RemoveFile(const std::string& path);  // a missing file is not an error
Status RenameFile(const std::string& from, const std::string& to);
bool FileExists(const std::string& path);
Status ReadFileToString(const std::string& path, std::string* out);
Status WriteStringToFile(const std::string& path, std::string_view data);  // tests and tools

// WritableFile appends to a file through a user-space buffer.
class WritableFile {
 public:
  // Create creates (truncating) path for writing.
  static Status Create(const std::string& path, size_t buffer_size,
                       std::unique_ptr<WritableFile>* out);
  ~WritableFile();
  WritableFile(const WritableFile&) = delete;
  WritableFile& operator=(const WritableFile&) = delete;

  Status Append(std::string_view data);
  Status Flush();  // buffered bytes -> file (no fsync)
  Status Sync();   // fsync (does not flush; call Flush first)
  int fd() const { return fd_; }
  Status Close();  // flush and close without fsync; safe to call twice
  const std::string& path() const { return path_; }

 private:
  WritableFile(std::string path, int fd, size_t buffer_size);
  Status WriteRaw(const char* p, size_t n);

  std::string path_;
  int fd_;
  std::string buf_;
  size_t cap_;
};

// FileObserver is told about every change the engine makes to its files, right after the
// change succeeds. The crash simulator (sim/sim_disk.h) uses it to know which bytes would
// survive a power cut. Reads, the LOCK file and fsyncs of duplicate descriptors are not
// reported. Calls come from whichever thread did the I/O.
class FileObserver {
 public:
  virtual ~FileObserver() = default;
  virtual void OnCreate(const std::string& path) = 0;  // created, or truncated to empty
  virtual void OnAppend(const std::string& path, std::string_view data) = 0;
  virtual void OnSync(const std::string& path) = 0;  // file contents are durable
  virtual void OnRename(const std::string& from, const std::string& to) = 0;
  virtual void OnRemove(const std::string& path) = 0;    // only when a file was removed
  virtual void OnSyncDir(const std::string& dir) = 0;    // creates, renames, removes are durable
};

// SetFileObserver installs o for the whole process (null to remove it). For tests and
// simulation: call it only while no database is open.
void SetFileObserver(FileObserver* o);

// ReadAt reads exactly n bytes at offset into dst. A short read (end of file) returns
// kCorrupt with "unexpected end of file"; other failures return kIOError.
Status ReadAt(int fd, uint64_t offset, size_t n, char* dst, std::string_view what);

// DirLock is the process lock on a data directory (flock on LOCK).
class DirLock {
 public:
  // Acquire creates or opens dir/LOCK and takes an exclusive, non-blocking flock.
  // A held lock returns kLocked.
  static Status Acquire(const std::string& dir, std::unique_ptr<DirLock>* out);
  ~DirLock();  // releases the lock
  DirLock(const DirLock&) = delete;
  DirLock& operator=(const DirLock&) = delete;

 private:
  explicit DirLock(int fd) : fd_(fd) {}
  int fd_;
};

}  // namespace lsm
