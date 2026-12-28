#include "lsm/file.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>

namespace lsm {

namespace {

std::atomic<FileObserver*> g_observer{nullptr};

// Observer is the one check every I/O call pays when nobody is watching.
inline FileObserver* Observer() { return g_observer.load(std::memory_order_acquire); }

}  // namespace

void SetFileObserver(FileObserver* o) { g_observer.store(o, std::memory_order_release); }

std::string JoinPath(const std::string& dir, std::string_view name) {
  std::string p = dir;
  if (!p.empty() && p.back() != '/') p += '/';
  p += name;
  return p;
}

std::string MakeFileName(const std::string& dir, uint64_t num, const char* ext) {
  char buf[40];
  std::snprintf(buf, sizeof buf, "%06llu%s", static_cast<unsigned long long>(num), ext);
  return JoinPath(dir, buf);
}

bool ParseFileName(std::string_view name, uint64_t* num, std::string* ext) {
  size_t dot = name.rfind('.');
  if (dot == std::string_view::npos) return false;
  std::string_view e = name.substr(dot);
  if (e != kWalExt && e != kSstExt) return false;
  std::string_view stem = name.substr(0, dot);
  if (stem.empty()) return false;
  uint64_t v = 0;
  auto [ptr, ec] = std::from_chars(stem.data(), stem.data() + stem.size(), v);
  if (ec != std::errc() || ptr != stem.data() + stem.size()) return false;
  *num = v;
  *ext = std::string(e);
  return true;
}

Status SyncFd(int fd, std::string_view what) {
#if defined(__APPLE__)
  for (;;) {
    if (fcntl(fd, F_FULLFSYNC, 0) == 0) return Status::OK();
    if (errno == EINTR) continue;
    if (errno != ENOTSUP && errno != EINVAL && errno != ENOTTY) {
      return Status::FromErrno(std::string("sync ") + std::string(what), errno);
    }
    break;  // file systems without F_FULLFSYNC: fall back to fsync
  }
#endif
  for (;;) {
    if (fsync(fd) == 0) return Status::OK();
    if (errno == EINTR) continue;
    return Status::FromErrno(std::string("sync ") + std::string(what), errno);
  }
}

Status SyncDir(const std::string& dir) {
  int fd = open(dir.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return Status::FromErrno("open " + dir, errno);
  Status s = SyncFd(fd, dir);
  close(fd);
  if (s.ok()) {
    if (FileObserver* o = Observer()) o->OnSyncDir(dir);
  }
  return s;
}

Status CreateDirAll(const std::string& dir) {
  if (dir.empty()) return Status::InvalidArgument("empty directory name");
  std::string cur;
  size_t i = 0;
  while (i <= dir.size()) {
    size_t j = dir.find('/', i);
    if (j == std::string::npos) j = dir.size();
    cur = dir.substr(0, j);
    if (!cur.empty()) {
      if (mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) {
        return Status::FromErrno("mkdir " + cur, errno);
      }
    }
    i = j + 1;
  }
  struct stat st;
  if (stat(dir.c_str(), &st) != 0) return Status::FromErrno("stat " + dir, errno);
  if (!S_ISDIR(st.st_mode)) return Status::IOError("mkdir " + dir + ": not a directory");
  return Status::OK();
}

Status ListDir(const std::string& dir, std::vector<std::string>* names) {
  names->clear();
  DIR* d = opendir(dir.c_str());
  if (d == nullptr) return Status::FromErrno("open " + dir, errno);
  while (struct dirent* e = readdir(d)) {
    std::string n = e->d_name;
    if (n == "." || n == "..") continue;
    names->push_back(std::move(n));
  }
  closedir(d);
  return Status::OK();
}

Status RemoveFile(const std::string& path) {
  if (unlink(path.c_str()) == 0) {
    if (FileObserver* o = Observer()) o->OnRemove(path);
  } else if (errno != ENOENT) {
    return Status::FromErrno("remove " + path, errno);
  }
  return Status::OK();
}

Status RenameFile(const std::string& from, const std::string& to) {
  if (rename(from.c_str(), to.c_str()) != 0) {
    return Status::FromErrno("rename " + from, errno);
  }
  if (FileObserver* o = Observer()) o->OnRename(from, to);
  return Status::OK();
}

bool FileExists(const std::string& path) {
  struct stat st;
  return stat(path.c_str(), &st) == 0;
}

Status ReadFileToString(const std::string& path, std::string* out) {
  out->clear();
  int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    if (errno == ENOENT) return Status::NotFound(path);
    return Status::FromErrno("open " + path, errno);
  }
  char buf[64 << 10];
  for (;;) {
    ssize_t n = read(fd, buf, sizeof buf);
    if (n < 0) {
      if (errno == EINTR) continue;
      int err = errno;
      close(fd);
      return Status::FromErrno("read " + path, err);
    }
    if (n == 0) break;
    out->append(buf, static_cast<size_t>(n));
  }
  close(fd);
  return Status::OK();
}

Status WriteStringToFile(const std::string& path, std::string_view data) {
  std::unique_ptr<WritableFile> f;
  Status s = WritableFile::Create(path, 64 << 10, &f);
  if (!s.ok()) return s;
  s = f->Append(data);
  if (s.ok()) s = f->Close();
  return s;
}

// WritableFile

WritableFile::WritableFile(std::string path, int fd, size_t buffer_size)
    : path_(std::move(path)), fd_(fd), cap_(buffer_size) {
  buf_.reserve(cap_);
}

WritableFile::~WritableFile() { (void)Close(); }

Status WritableFile::Create(const std::string& path, size_t buffer_size,
                            std::unique_ptr<WritableFile>* out) {
  int fd = open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
  if (fd < 0) return Status::FromErrno("open " + path, errno);
  if (FileObserver* o = Observer()) o->OnCreate(path);
  out->reset(new WritableFile(path, fd, buffer_size));
  return Status::OK();
}

Status WritableFile::WriteRaw(const char* p, size_t n) {
  while (n > 0) {
    ssize_t w = write(fd_, p, n);
    if (w < 0) {
      if (errno == EINTR) continue;
      return Status::FromErrno("write " + path_, errno);
    }
    if (FileObserver* o = Observer()) {
      o->OnAppend(path_, std::string_view(p, static_cast<size_t>(w)));
    }
    p += w;
    n -= static_cast<size_t>(w);
  }
  return Status::OK();
}

Status WritableFile::Append(std::string_view data) {
  if (fd_ < 0) return Status::IOError("write " + path_ + ": file closed");
  if (buf_.size() + data.size() <= cap_) {
    buf_.append(data);
    return Status::OK();
  }
  Status s = Flush();
  if (!s.ok()) return s;
  if (data.size() <= cap_) {
    buf_.append(data);
    return Status::OK();
  }
  return WriteRaw(data.data(), data.size());
}

Status WritableFile::Flush() {
  if (fd_ < 0) return Status::IOError("write " + path_ + ": file closed");
  if (buf_.empty()) return Status::OK();
  Status s = WriteRaw(buf_.data(), buf_.size());
  buf_.clear();
  return s;
}

Status WritableFile::Sync() {
  if (fd_ < 0) return Status::IOError("sync " + path_ + ": file closed");
  Status s = SyncFd(fd_, path_);
  if (s.ok()) {
    if (FileObserver* o = Observer()) o->OnSync(path_);
  }
  return s;
}

Status WritableFile::Close() {
  if (fd_ < 0) return Status::OK();
  Status s = Flush();
  if (close(fd_) != 0 && s.ok()) s = Status::FromErrno("close " + path_, errno);
  fd_ = -1;
  return s;
}

Status ReadAt(int fd, uint64_t offset, size_t n, char* dst, std::string_view what) {
  size_t done = 0;
  while (done < n) {
    ssize_t r = pread(fd, dst + done, n - done, static_cast<off_t>(offset + done));
    if (r < 0) {
      if (errno == EINTR) continue;
      return Status::FromErrno(std::string("read ") + std::string(what), errno);
    }
    if (r == 0) return Status::Corrupt(std::string(what) + ": unexpected end of file");
    done += static_cast<size_t>(r);
  }
  return Status::OK();
}

// DirLock

Status DirLock::Acquire(const std::string& dir, std::unique_ptr<DirLock>* out) {
  std::string path = JoinPath(dir, kLockFileName);
  int fd = open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
  if (fd < 0) return Status::FromErrno("open " + path, errno);
  if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    int err = errno;
    close(fd);
    return Status::Locked(std::strerror(err));
  }
  out->reset(new DirLock(fd));
  return Status::OK();
}

DirLock::~DirLock() {
  flock(fd_, LOCK_UN);
  close(fd_);
}

}  // namespace lsm
