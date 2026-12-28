// The write path: validation, group commit, memtable rotation and the WAL syncer.
//
// Writers queue up under mu_. The writer at the front of the queue becomes the
// leader: it makes room (stalling if needed), takes every queued write behind it into
// one group (up to 1024 requests or 4 MiB), appends one WAL record per batch, flushes
// once, fsyncs once (SyncMode::kAlways), applies the batches to the memtable and then
// wakes the followers with their result. The next writer in line becomes the next
// leader, so concurrent writers share each fsync.

#include <unistd.h>

#include <cerrno>

#include "lsm/coding.h"
#include "lsm/db_impl.h"

namespace lsm {

namespace {

Status ValidateKV(std::string_view key, std::string_view value) {
  if (key.empty()) return Status::EmptyKey();
  if (key.size() > kMaxKeySize) return Status::KeyTooLarge();
  if (value.size() > kMaxValueSize) return Status::ValueTooLarge();
  return Status::OK();
}

}  // namespace

Status DB::Impl::Put(std::string_view key, std::string_view value) {
  if (closed_flag_.load()) return Status::Closed();
  Status s = ValidateKV(key, value);
  if (!s.ok()) return s;
  Batch b;
  b.Put(key, value);
  Writer w;
  w.batch = &b;
  return SubmitWrite(&w);
}

Status DB::Impl::Delete(std::string_view key) {
  if (closed_flag_.load()) return Status::Closed();
  Status s = ValidateKV(key, {});
  if (!s.ok()) return s;
  Batch b;
  b.Delete(key);
  Writer w;
  w.batch = &b;
  return SubmitWrite(&w);
}

Status DB::Impl::Write(const Batch& b) {
  if (closed_flag_.load()) return Status::Closed();
  if (b.Len() == 0) return Status::OK();
  Status s = b.Validate();
  if (!s.ok()) return s;
  Writer w;
  w.batch = &b;
  return SubmitWrite(&w);
}

Status DB::Impl::SubmitWrite(Writer* w) {
  Status s = Submit(w);
  if (s.ok() && opts_.inline_background && ImmPending()) RunBackgroundInline();
  return s;
}

bool DB::Impl::ImmPending() const {
  std::lock_guard l(mu_);
  return !imm_.empty();
}

// RunBackgroundInline does one round of what FlusherLoop and CompactorLoop do, on the
// calling thread. Concurrent callers are safe: FlushPending serializes on flush_mu_ and
// compactions on compact_mu_.
void DB::Impl::RunBackgroundInline() {
  FlushPending();
  if (opts_.disable_auto_compaction) return;
  Status s;
  {
    std::lock_guard cl(compact_mu_);
    s = RunAutoCompactions();
  }
  if (!s.ok() && !s.Is(Code::kAborted) && !s.Is(Code::kClosed)) {
    SetBgErr(s.WithContext("lsm: compaction"));
  }
}

Status DB::Impl::Flush() {
  if (closed_flag_.load()) return Status::Closed();
  Writer w;
  w.rotate = true;
  Status s = Submit(&w);
  if (!s.ok()) return s;
  if (opts_.inline_background) {
    RunBackgroundInline();
  } else {
    flush_signal_.Notify();
  }

  std::unique_lock l(mu_);
  uint64_t target = imm_pushed_;
  bg_cv_.wait(l, [&] { return imm_flushed_ >= target || closed_ || !bg_err_.ok(); });
  if (imm_flushed_ >= target) return Status::OK();
  if (!bg_err_.ok()) return bg_err_;
  return Status::Closed();
}

Writer* DB::Impl::NextLeaderLocked() {
  if (writers_.empty()) {
    writers_empty_cv_.notify_all();
    return nullptr;
  }
  return writers_.front();
}

void DB::Impl::SignalWriter(Writer* w, int state) {
  w->state.store(state, std::memory_order_release);
  w->sem.release();  // last access: w may be gone once this returns
}

Status DB::Impl::Submit(Writer* w) {
  std::unique_lock l(mu_);
  if (closed_) return Status::Closed();
  writers_.push_back(w);
  if (writers_.size() > 1) {
    l.unlock();
    w->sem.acquire();
    if (w->state.load(std::memory_order_acquire) == Writer::kDone) return w->status;
    l.lock();
  }

  // w is the leader.
  if (w->rotate) {
    Status s = MakeRoomForWrite(l, /*force=*/true);
    writers_.pop_front();
    Writer* next = NextLeaderLocked();
    l.unlock();
    if (next) SignalWriter(next, Writer::kLeader);
    return s;
  }

  Status s = MakeRoomForWrite(l, /*force=*/false);
  std::vector<Writer*>& group = group_;
  group.clear();
  size_t bytes = 0;
  for (Writer* x : writers_) {
    if (x->rotate) break;
    if (!group.empty() && (group.size() >= kMaxGroupRequests || bytes >= kMaxGroupBytes)) break;
    group.push_back(x);
    bytes += x->batch->Size();
  }
  std::vector<Writer*> mine;
  mine.swap(group);  // group_ may be reused by the next leader once mu_ is released

  if (s.ok()) {
    // Only the leader changes mem_, so the pointer stays valid without mu_.
    MemTable* mem = mem_.get();
    l.unlock();
    s = WriteGroup(mine, mem);
    l.lock();
  }

  for (size_t i = 0; i < mine.size(); i++) writers_.pop_front();
  Writer* next = NextLeaderLocked();
  l.unlock();

  // Hand off the lead first so the next group can start while followers wake.
  if (next) SignalWriter(next, Writer::kLeader);
  for (Writer* x : mine) {
    if (x == w) continue;
    x->status = s;
    SignalWriter(x, Writer::kDone);
  }
  l.lock();
  if (group_.capacity() < mine.capacity()) group_.swap(mine);
  return s;
}

Status DB::Impl::WriteGroup(const std::vector<Writer*>& group, MemTable* mem) {
  CounterSet& c = ctr_.Local();
  Status s;
  {
    std::lock_guard wl(wal_mu_);
    uint64_t total = 0;
    for (Writer* x : group) {
      size_t n = 0;
      s = wal_->AddRecord(x->batch->Data(), &n);
      if (!s.ok()) break;
      total += n;
    }
    CounterSet::Add(c.wal_bytes, total);
    if (s.ok()) s = wal_->Flush();
    if (s.ok()) {
      bool force = false;
      for (Writer* x : group) force = force || x->force_sync;
      if (opts_.sync_mode == SyncMode::kAlways || force) {
        s = wal_->Sync();
        CounterSet::Add(c.wal_syncs);
        if (s.ok() && opts_.sync_mode != SyncMode::kAlways) wal_dirty_ = false;
      } else {
        wal_dirty_ = true;
      }
    }
  }
  if (!s.ok()) {
    s = s.WithContext("lsm: wal");
    SetBgErr(s);
    return s;
  }

  uint64_t puts = 0, deletes = 0;
  for (Writer* x : group) {
    s = mem->Apply(x->batch->Data());
    if (!s.ok()) {
      s = s.WithContext("lsm: apply");
      SetBgErr(s);
      return s;
    }
    puts += x->batch->Puts();
    deletes += x->batch->Deletes();
  }
  CounterSet::Add(c.write_groups);
  CounterSet::Add(c.batches, group.size());
  CounterSet::Add(c.puts, puts);
  CounterSet::Add(c.deletes, deletes);
  return Status::OK();
}

// MakeRoomForWrite stalls while L0 is full, or while the immutable queue is full and
// a rotation is needed, then rotates the memtable if it is due (or forced and
// non-empty). mu_ is held on entry and on return.
//
// In inline mode there is nobody to wait for: the caller does the flush and compactions
// itself (with mu_ released) and looks again. If that did not help, a full L0 is ignored
// because nothing can shrink it, and a full immutable queue is an error.
Status DB::Impl::MakeRoomForWrite(std::unique_lock<std::mutex>& l, bool force) {
  bool stalled = false;
  bool worked_inline = false;
  for (;;) {
    if (closed_) return Status::Closed();
    if (!bg_err_.ok()) return bg_err_;
    int l0 = 0;
    for (const TablePtr& t : current_->tables) {
      if (t->tier == 0) l0++;
    }
    bool l0_stop = !opts_.disable_auto_compaction && l0 >= opts_.l0_stop_writes;
    if (worked_inline) l0_stop = false;
    // Overwrites keep the accounted size flat while the arena keeps growing, so the
    // arena's real footprint also forces a rotation.
    bool need_rotate =
        mem_->ApproxSize() >= opts_.memtable_size ||
        mem_->ArenaUsage() >= static_cast<size_t>(2 * opts_.memtable_size) + (1 << 20) ||
        (force && mem_->Count() > 0);
    bool imm_full =
        need_rotate && static_cast<int>(imm_.size()) >= opts_.max_immutable_memtables;
    if ((l0_stop || imm_full) && opts_.inline_background) {
      if (worked_inline) return Status::IOError("lsm: inline mode could not make room");
      worked_inline = true;
      l.unlock();
      RunBackgroundInline();
      l.lock();
      continue;
    }
    if (l0_stop || imm_full) {
      if (!stalled) {
        stalled = true;
        CounterSet::Add(ctr_.Local().write_stalls);
      }
      flush_signal_.Notify();
      compact_signal_.Notify();
      bg_cv_.wait(l);
      continue;
    }
    if (need_rotate) return Rotate(l);
    return Status::OK();
  }
}

// Rotate moves the active memtable to the immutable queue and starts a new WAL. The
// file I/O runs without mu_ so readers and the flusher are never stuck behind an
// fsync; only the leader changes wal_ and mem_, so this is safe.
//
// Durability of the retired WAL: with SyncMode::kAlways every commit group was
// already fsynced, so nothing is left to do. With kInterval the retired WAL and the
// directory entry of the new one are fsynced by the syncer right away (not on the
// commit path), which keeps the "at most one interval" guarantee. kNever skips both.
Status DB::Impl::Rotate(std::unique_lock<std::mutex>& l) {
  uint64_t num = AllocFileNum();
  l.unlock();
  const bool interval = opts_.sync_mode == SyncMode::kInterval;
  std::unique_ptr<WalWriter> nw;
  Status s = WalWriter::Create(dir_, num, &nw, /*sync_dir=*/opts_.sync_mode == SyncMode::kAlways);
  if (!s.ok()) {
    s = s.WithContext("lsm: create wal");
  } else {
    std::lock_guard wl(wal_mu_);
    Status ws = wal_->Flush();
    if (ws.ok() && interval && wal_dirty_) {
      int fd = ::dup(wal_->fd());
      if (fd < 0) {
        ws = Status::FromErrno("dup wal", errno);
      } else {
        pending_sync_fds_.push_back(fd);
      }
    }
    if (interval) pending_dir_sync_ = true;
    Status cs = wal_->Close();
    if (ws.ok()) ws = cs;
    wal_ = std::move(nw);
    wal_dirty_ = false;
    if (!ws.ok()) s = ws.WithContext("lsm: rotate wal");
  }
  if (s.ok() && interval) {
    std::lock_guard sl(syncer_mu_);
    sync_now_ = true;
    syncer_cv_.notify_one();
  }
  auto nm = std::make_shared<MemTable>();
  nm->wal_num = num;
  l.lock();
  if (!s.ok()) {
    SetBgErrLocked(s);
    return s;
  }
  imm_.push_back(mem_);
  imm_pushed_++;
  mem_ = std::move(nm);
  InstallSuperVersionLocked();
  bg_cv_.notify_all();
  flush_signal_.Notify();
  return Status::OK();
}

// SyncerLoop fsyncs the WAL every sync_interval when unsynced bytes exist, plus any
// work queued by rotations. The fsyncs run on duplicate descriptors without
// wal_mu_, so commit groups keep going while the disk works (and a rotation may
// close the original descriptor meanwhile). sync_work_mu_ covers each round, so that
// SyncPending can wait for the descriptors of a round in flight to be closed.
void DB::Impl::SyncerLoop() {
  std::unique_lock l(syncer_mu_);
  for (;;) {
    if (syncer_cv_.wait_for(l, opts_.sync_interval, [&] { return stop_ || sync_now_; }) &&
        stop_) {
      return;
    }
    sync_now_ = false;
    l.unlock();
    {
      std::lock_guard round(sync_work_mu_);
      Status s = SyncPendingLocked();
      int fd = -1;
      {
        std::lock_guard wl(wal_mu_);
        if (wal_dirty_ && wal_) {
          fd = ::dup(wal_->fd());
          if (fd < 0 && s.ok()) s = Status::FromErrno("dup wal", errno);
          wal_dirty_ = false;
        }
      }
      if (fd >= 0) {
        Status ss = SyncFd(fd, "wal");
        ::close(fd);
        CounterSet::Add(ctr_.Local().wal_syncs);
        if (s.ok()) s = ss;
      }
      if (!s.ok()) SetBgErr(s.WithContext("lsm: wal sync"));
    }
    l.lock();
  }
}

Status DB::Impl::SyncPending() {
  std::lock_guard round(sync_work_mu_);
  return SyncPendingLocked();
}

Status DB::Impl::SyncPendingLocked() {
  std::vector<int> fds;
  bool dir = false;
  {
    std::lock_guard wl(wal_mu_);
    fds.swap(pending_sync_fds_);
    dir = pending_dir_sync_;
    pending_dir_sync_ = false;
  }
  Status s;
  for (int fd : fds) {
    Status ss = SyncFd(fd, "wal");
    ::close(fd);
    CounterSet::Add(ctr_.Local().wal_syncs);
    if (s.ok()) s = ss;
  }
  if (dir) {
    Status ss = SyncDir(dir_);
    if (s.ok()) s = ss;
  }
  return s;
}

}  // namespace lsm
