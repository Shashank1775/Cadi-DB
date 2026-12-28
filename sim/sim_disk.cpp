#include "sim/sim_disk.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <mutex>
#include <set>

namespace sim {

const char* OpName(DiskEvent::Op op) {
  switch (op) {
    case DiskEvent::Op::kCreate:
      return "create";
    case DiskEvent::Op::kAppend:
      return "append";
    case DiskEvent::Op::kSync:
      return "sync";
    case DiskEvent::Op::kRename:
      return "rename";
    case DiskEvent::Op::kRemove:
      return "remove";
    case DiskEvent::Op::kSyncDir:
      return "syncdir";
  }
  return "?";
}

namespace {

// An inode is a file's contents, independent of any name. data holds every byte the
// process wrote; the first `synced` of them are durable.
struct Inode {
  std::string data;
  uint64_t synced = 0;
};

// DirOp is one change to the directory that has not been fsynced yet. It carries the
// inode so that replaying it on the durable directory does not depend on what the name
// pointed at there.
struct DirOp {
  enum class Kind { kBind, kRename, kUnbind };
  Kind kind;
  std::string name;  // kBind: the new name; kRename: the old name; kUnbind: the removed name
  std::string to;    // kRename only
  int ino;
};

using Dir = std::map<std::string, int>;

void ApplyDirOp(const DirOp& op, Dir* dir) {
  switch (op.kind) {
    case DirOp::Kind::kBind:
      (*dir)[op.name] = op.ino;
      break;
    case DirOp::Kind::kRename:
      dir->erase(op.name);
      (*dir)[op.to] = op.ino;
      break;
    case DirOp::Kind::kUnbind: {
      auto it = dir->find(op.name);
      if (it != dir->end() && it->second == op.ino) dir->erase(it);
      break;
    }
  }
}

// State is the modelled disk. `live` is what the running process sees. `durable` is the
// directory as the disk has it, and `pending` the directory operations since the last
// fsync of the directory: a crash keeps either none of them or all of them, because
// operations are applied in order and the log is not cut anywhere we model.
struct State {
  std::map<int, Inode> inodes;
  int next_ino = 1;
  Dir live;
  Dir durable;
  std::vector<DirOp> pending;

  // DropUnreachable forgets files that no crash can bring back.
  void DropUnreachable() {
    std::set<int> keep;
    for (const auto& [name, ino] : live) keep.insert(ino);
    for (const auto& [name, ino] : durable) keep.insert(ino);
    for (const DirOp& op : pending) keep.insert(op.ino);
    std::erase_if(inodes, [&](const auto& e) { return !keep.count(e.first); });
  }

  void Apply(const DiskEvent& e, std::string_view data) {
    switch (e.op) {
      case DiskEvent::Op::kCreate: {
        // A new inode even when the name exists: if the name is not durable, the old
        // file comes back with its synced bytes after a crash.
        int ino = next_ino++;
        inodes[ino] = Inode{};
        live[e.name] = ino;
        pending.push_back({DirOp::Kind::kBind, e.name, "", ino});
        break;
      }
      case DiskEvent::Op::kAppend: {
        auto it = live.find(e.name);
        if (it != live.end()) inodes[it->second].data.append(data);
        break;
      }
      case DiskEvent::Op::kSync: {
        auto it = live.find(e.name);
        if (it != live.end()) {
          Inode& n = inodes[it->second];
          n.synced = n.data.size();
        }
        break;
      }
      case DiskEvent::Op::kRename: {
        auto it = live.find(e.name);
        if (it == live.end()) break;
        int ino = it->second;
        live.erase(it);
        live[e.to] = ino;
        pending.push_back({DirOp::Kind::kRename, e.name, e.to, ino});
        break;
      }
      case DiskEvent::Op::kRemove: {
        auto it = live.find(e.name);
        if (it == live.end()) break;
        int ino = it->second;
        live.erase(it);
        pending.push_back({DirOp::Kind::kUnbind, e.name, "", ino});
        break;
      }
      case DiskEvent::Op::kSyncDir:
        for (const DirOp& op : pending) ApplyDirOp(op, &durable);
        pending.clear();
        break;
    }
  }

  DiskImage Image(Survival s) const {
    Dir dir = durable;
    if (s != Survival::kSyncedOnly) {
      for (const DirOp& op : pending) ApplyDirOp(op, &dir);
    }
    DiskImage image;
    for (const auto& [name, ino] : dir) {
      const Inode& n = inodes.at(ino);
      uint64_t keep = n.synced;
      if (s == Survival::kTorn) keep += (n.data.size() - n.synced) / 2;
      if (s == Survival::kEverything) keep = n.data.size();
      image[name] = n.data.substr(0, keep);
    }
    return image;
  }
};

}  // namespace

struct SimDisk::Impl {
  std::string dir;
  mutable std::mutex mu;
  State base;  // the state at BeginTrace
  State cur;   // base with every event applied
  std::vector<DiskEvent> events;
  std::vector<std::string> data;  // data[i] is what events[i] appended, empty otherwise

  // NameIn returns the file name if path is directly inside dir.
  bool NameIn(const std::string& path, std::string* name) const {
    size_t slash = path.rfind('/');
    if (slash == std::string::npos) return false;
    std::string parent = path.substr(0, slash);
    while (parent.size() > 1 && parent.back() == '/') parent.pop_back();
    if (parent.empty()) parent = "/";
    if (parent != dir) return false;
    *name = path.substr(slash + 1);
    return !name->empty();
  }

  void Record(DiskEvent e, std::string_view bytes = {}) {
    cur.Apply(e, bytes);
    events.push_back(std::move(e));
    data.emplace_back(bytes);
  }
};

SimDisk::SimDisk(std::string dir) : impl_(std::make_unique<Impl>()) {
  while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
  impl_->dir = std::move(dir);
  std::vector<std::string> names;
  if (lsm::ListDir(impl_->dir, &names).ok()) {
    State& st = impl_->cur;
    for (const std::string& name : names) {
      if (name == lsm::kLockFileName) continue;
      Inode n;
      if (!lsm::ReadFileToString(lsm::JoinPath(impl_->dir, name), &n.data).ok()) continue;
      n.synced = n.data.size();
      int ino = st.next_ino++;
      st.inodes[ino] = std::move(n);
      st.live[name] = ino;
      st.durable[name] = ino;
    }
  }
  impl_->base = impl_->cur;
}

SimDisk::~SimDisk() = default;

void SimDisk::OnCreate(const std::string& path) {
  std::string name;
  if (!impl_->NameIn(path, &name)) return;
  std::lock_guard l(impl_->mu);
  impl_->Record({DiskEvent::Op::kCreate, name, "", 0});
}

void SimDisk::OnAppend(const std::string& path, std::string_view data) {
  std::string name;
  if (!impl_->NameIn(path, &name)) return;
  std::lock_guard l(impl_->mu);
  impl_->Record({DiskEvent::Op::kAppend, name, "", data.size()}, data);
}

void SimDisk::OnSync(const std::string& path) {
  std::string name;
  if (!impl_->NameIn(path, &name)) return;
  std::lock_guard l(impl_->mu);
  impl_->Record({DiskEvent::Op::kSync, name, "", 0});
}

void SimDisk::OnRename(const std::string& from, const std::string& to) {
  std::string a, b;
  bool in_from = impl_->NameIn(from, &a);
  bool in_to = impl_->NameIn(to, &b);
  if (!in_from && !in_to) return;
  // The engine never moves files across directories. If one side is outside, treat the
  // move as a create or a remove of the inside name.
  std::lock_guard l(impl_->mu);
  if (in_from && in_to) {
    impl_->Record({DiskEvent::Op::kRename, a, b, 0});
  } else if (in_from) {
    impl_->Record({DiskEvent::Op::kRemove, a, "", 0});
  } else {
    impl_->Record({DiskEvent::Op::kCreate, b, "", 0});
  }
}

void SimDisk::OnRemove(const std::string& path) {
  std::string name;
  if (!impl_->NameIn(path, &name)) return;
  std::lock_guard l(impl_->mu);
  impl_->Record({DiskEvent::Op::kRemove, name, "", 0});
}

void SimDisk::OnSyncDir(const std::string& dir) {
  std::string d = dir;
  while (d.size() > 1 && d.back() == '/') d.pop_back();
  if (d != impl_->dir) return;
  std::lock_guard l(impl_->mu);
  impl_->Record({DiskEvent::Op::kSyncDir, "", "", 0});
}

void SimDisk::BeginTrace() {
  std::lock_guard l(impl_->mu);
  impl_->cur.DropUnreachable();
  impl_->base = impl_->cur;
  impl_->events.clear();
  impl_->data.clear();
}

std::vector<DiskEvent> SimDisk::Events() const {
  std::lock_guard l(impl_->mu);
  return impl_->events;
}

DiskImage SimDisk::ImageAfter(size_t n, Survival s) const {
  std::lock_guard l(impl_->mu);
  n = std::min(n, impl_->events.size());
  State st = impl_->base;
  for (size_t i = 0; i < n; i++) st.Apply(impl_->events[i], impl_->data[i]);
  return st.Image(s);
}

uint64_t SimDisk::SyncedBytes(const std::string& name) const {
  std::lock_guard l(impl_->mu);
  auto it = impl_->cur.live.find(name);
  if (it == impl_->cur.live.end()) return 0;
  return impl_->cur.inodes.at(it->second).synced;
}

lsm::Status WriteImage(const DiskImage& image, const std::string& dir) {
  lsm::Status s = lsm::CreateDirAll(dir);
  if (!s.ok()) return s;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    std::filesystem::remove_all(entry.path(), ec);
  }
  for (const auto& [name, bytes] : image) {
    std::string path = lsm::JoinPath(dir, name);
    int fd = ::open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
    if (fd < 0) return lsm::Status::FromErrno("open " + path, errno);
    const char* p = bytes.data();
    size_t left = bytes.size();
    while (left > 0) {
      ssize_t w = ::write(fd, p, left);
      if (w < 0) {
        if (errno == EINTR) continue;
        int err = errno;
        ::close(fd);
        return lsm::Status::FromErrno("write " + path, err);
      }
      p += w;
      left -= static_cast<size_t>(w);
    }
    if (::close(fd) != 0) return lsm::Status::FromErrno("close " + path, errno);
  }
  return lsm::Status::OK();
}

}  // namespace sim
