#include "lsm/wal.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "lsm/coding.h"
#include "lsm/crc32c.h"
#include "lsm/db.h"

namespace lsm {

namespace {
constexpr size_t kWalWriteBufSize = 256 << 10;
}

Status WalWriter::Create(const std::string& dir, uint64_t num, std::unique_ptr<WalWriter>* out,
                         bool sync_dir) {
  std::string path = WalFileName(dir, num);
  std::unique_ptr<WritableFile> f;
  Status s = WritableFile::Create(path, kWalWriteBufSize, &f);
  if (!s.ok()) return s;
  if (sync_dir) s = SyncDir(dir);
  if (!s.ok()) {
    (void)f->Close();
    (void)RemoveFile(path);
    return s;
  }
  out->reset(new WalWriter(num, std::move(f)));
  return Status::OK();
}

Status WalWriter::AddRecord(std::string_view payload, size_t* n) {
  if (payload.empty()) return Status::InvalidArgument("lsm: wal: empty record payload");
  if (payload.size() > kMaxBatchBytes) return Status::BatchTooLarge();
  char hdr[kWalHeaderSize];
  PutFixed32(hdr, Crc32c(payload));
  PutFixed32(hdr + 4, static_cast<uint32_t>(payload.size()));
  Status s = file_->Append(std::string_view(hdr, sizeof hdr));
  if (s.ok()) s = file_->Append(payload);
  if (s.ok() && n != nullptr) *n = kWalHeaderSize + payload.size();
  return s;
}

namespace {

// SequentialReader reads a file front to back through a buffer.
class SequentialReader {
 public:
  explicit SequentialReader(int fd) : fd_(fd), buf_(kWalWriteBufSize, '\0') {}

  // Read fills dst with exactly n bytes. It returns false at end of file (short) and
  // sets *err for I/O failures.
  bool Read(char* dst, size_t n, Status* err) {
    while (n > 0) {
      if (pos_ == len_) {
        ssize_t r = read(fd_, buf_.data(), buf_.size());
        if (r < 0) {
          if (errno == EINTR) continue;
          *err = Status::FromErrno("read wal", errno);
          return false;
        }
        if (r == 0) return false;
        pos_ = 0;
        len_ = static_cast<size_t>(r);
      }
      size_t take = std::min(n, len_ - pos_);
      std::memcpy(dst, buf_.data() + pos_, take);
      pos_ += take;
      dst += take;
      n -= take;
    }
    return true;
  }

 private:
  int fd_;
  std::string buf_;
  size_t pos_ = 0;
  size_t len_ = 0;
};

}  // namespace

Status ReplayWal(const std::string& path, const std::function<Status(std::string_view)>& fn,
                 int* count) {
  *count = 0;
  int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return Status::FromErrno("open " + path, errno);
  struct stat st;
  if (fstat(fd, &st) != 0) {
    int err = errno;
    close(fd);
    return Status::FromErrno("stat " + path, err);
  }
  uint64_t remaining = static_cast<uint64_t>(st.st_size);
  SequentialReader in(fd);
  Status result;
  std::string payload;
  char hdr[kWalHeaderSize];
  for (;;) {
    if (remaining < kWalHeaderSize) break;
    Status err;
    if (!in.Read(hdr, sizeof hdr, &err)) {
      result = err;
      break;
    }
    remaining -= kWalHeaderSize;
    uint32_t crc = GetFixed32(hdr);
    uint32_t n = GetFixed32(hdr + 4);
    if (n == 0 || n > kMaxBatchBytes || n > remaining) break;
    payload.resize(n);
    if (!in.Read(payload.data(), n, &err)) {
      result = err;
      break;
    }
    remaining -= n;
    if (Crc32c(payload) != crc) break;
    if (!ValidBatchPayload(payload)) break;
    Status s = fn(payload);
    if (!s.ok()) {
      result = s;
      break;
    }
    ++*count;
  }
  close(fd);
  return result;
}

}  // namespace lsm
