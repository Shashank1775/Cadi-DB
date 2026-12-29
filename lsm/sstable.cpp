#include "lsm/sstable.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <utility>

#include "lsm/bloom.h"
#include "lsm/coding.h"
#include "lsm/crc32c.h"

namespace lsm {

namespace {

constexpr int kDefaultBlockSize = 4096;
constexpr size_t kWriteBufSize = 64 << 10;

Status Corrupt(const std::string& path, std::string_view detail) {
  return Status::Corrupt(path + ": " + std::string(detail));
}

}  // namespace

// TableWriter

TableWriter::TableWriter(std::string path, std::unique_ptr<WritableFile> f, int block_size,
                         int bloom_bits)
    : path_(std::move(path)), file_(std::move(f)), block_size_(block_size), bloom_bits_(bloom_bits) {}

TableWriter::~TableWriter() { Abort(); }

Status TableWriter::Create(const std::string& path, int block_size, int bloom_bits,
                           std::unique_ptr<TableWriter>* out) {
  std::unique_ptr<WritableFile> f;
  Status s = WritableFile::Create(path, kWriteBufSize, &f);
  if (!s.ok()) return s;
  if (block_size <= 0) block_size = kDefaultBlockSize;
  if (bloom_bits < 0) bloom_bits = 0;
  out->reset(new TableWriter(path, std::move(f), block_size, bloom_bits));
  return Status::OK();
}

Status TableWriter::Add(uint8_t kind, std::string_view key, std::string_view value) {
  if (state_ != 0) return Status::InvalidArgument("lsm: sstable writer is already finished or aborted");
  if (!err_.ok()) return err_;
  if (kind != kKindPut && kind != kKindDelete) {
    return Status::InvalidArgument("lsm: sstable: invalid entry kind " + std::to_string(kind));
  }
  if (key.empty()) return Status::EmptyKey();
  if (count_ > 0 && key.compare(last_key_) <= 0) {
    return Status::InvalidArgument("lsm: sstable: key is not greater than the previous key");
  }
  if (count_ == 0) smallest_.assign(key);
  AppendEntry(&block_, kind, key, value);
  last_key_.assign(key);
  if (bloom_bits_ > 0) hashes_.push_back(BloomHash(key));
  count_++;
  if (block_.size() >= static_cast<size_t>(block_size_)) {
    Status s = FlushBlock();
    if (!s.ok()) {
      err_ = s;
      return s;
    }
  }
  return Status::OK();
}

Status TableWriter::WriteChecked(std::string_view data) {
  Status s = file_->Append(data);
  if (!s.ok()) return s;
  char c[4];
  PutFixed32(c, Crc32c(data));
  s = file_->Append(std::string_view(c, 4));
  if (!s.ok()) return s;
  offset_ += data.size() + 4;
  return Status::OK();
}

Status TableWriter::FlushBlock() {
  uint64_t off = offset_;
  Status s = WriteChecked(block_);
  if (!s.ok()) return s;
  index_.push_back(BlockHandle{last_key_, off, block_.size()});
  block_.clear();
  return Status::OK();
}

std::string EncodeIndex(std::string_view smallest, const std::vector<BlockHandle>& handles) {
  std::string b;
  AppendUvarint(&b, smallest.size());
  b.append(smallest);
  AppendUvarint(&b, handles.size());
  for (const BlockHandle& h : handles) {
    AppendUvarint(&b, h.last_key.size());
    b.append(h.last_key);
    AppendUvarint(&b, h.offset);
    AppendUvarint(&b, h.length);
  }
  return b;
}

Status TableWriter::Finish(int64_t* size) {
  if (state_ != 0) return Status::InvalidArgument("lsm: sstable writer is already finished or aborted");
  if (count_ == 0) {
    Abort();
    return Status::InvalidArgument("lsm: sstable: refusing to write an empty table");
  }
  Status s = FinishInternal(size);
  if (!s.ok()) {
    Abort();
    return s;
  }
  state_ = 1;
  return Status::OK();
}

Status TableWriter::FinishInternal(int64_t* size) {
  if (!err_.ok()) return err_;
  Status s;
  if (!block_.empty()) {
    s = FlushBlock();
    if (!s.ok()) return s;
  }
  uint64_t bloom_off = 0, bloom_len = 0;
  if (bloom_bits_ > 0) {
    std::string filter = BuildBloom(hashes_, bloom_bits_);
    bloom_off = offset_;
    s = WriteChecked(filter);
    if (!s.ok()) return s;
    bloom_len = filter.size();
  }
  uint64_t index_off = offset_;
  std::string idx = EncodeIndex(smallest_, index_);
  s = WriteChecked(idx);
  if (!s.ok()) return s;
  char foot[kFooterSize];
  PutFixed64(foot + 0, bloom_off);
  PutFixed64(foot + 8, bloom_len);
  PutFixed64(foot + 16, index_off);
  PutFixed64(foot + 24, idx.size());
  PutFixed64(foot + 32, static_cast<uint64_t>(count_));
  PutFixed64(foot + 40, kTableMagic);
  s = file_->Append(std::string_view(foot, kFooterSize));
  if (!s.ok()) return s;
  offset_ += kFooterSize;
  s = file_->Flush();
  if (s.ok()) s = file_->Sync();
  if (s.ok()) s = file_->Close();
  if (!s.ok()) return s;
  *size = static_cast<int64_t>(offset_);
  return Status::OK();
}

void TableWriter::Abort() {
  if (state_ == 1) return;
  state_ = 2;
  if (file_) {
    (void)file_->Close();
    file_.reset();
    (void)RemoveFile(path_);
  }
}

// Table

namespace {

// Fits reports whether [off, off+n) followed by a 4-byte CRC lies within [0, limit).
bool Fits(uint64_t off, uint64_t n, uint64_t limit) {
  if (off > limit || n > limit - off) return false;
  return limit - off - n >= 4;
}

Status ReadChecked(int fd, const std::string& path, uint64_t off, uint64_t n, std::string_view what,
                   std::string* out) {
  out->resize(n + 4);
  Status s = ReadAt(fd, off, n + 4, out->data(), path + ": " + std::string(what));
  if (!s.ok()) return s;
  if (Crc32c(out->data(), n) != GetFixed32(out->data() + n)) {
    return Corrupt(path, std::string(what) + ": checksum mismatch");
  }
  out->resize(n);
  return Status::OK();
}

bool ReadBytes(const char** p, const char* end, std::string_view* out) {
  uint64_t n;
  if (!GetUvarint(p, end, &n)) return false;
  if (n > static_cast<uint64_t>(end - *p)) return false;
  *out = std::string_view(*p, n);
  *p += n;
  return true;
}

// DecodeIndex decodes an index block. Handles must lie inside [0, data_end) and have
// ascending last keys.
bool DecodeIndex(std::string_view b, uint64_t data_end, std::string* smallest,
                 std::vector<BlockHandle>* handles, std::string* why) {
  const char* p = b.data();
  const char* end = p + b.size();
  std::string_view sm;
  uint64_t n;
  if (!ReadBytes(&p, end, &sm) || !GetUvarint(&p, end, &n)) {
    *why = "malformed varint";
    return false;
  }
  if (n == 0) {
    *why = "no data blocks";
    return false;
  }
  if (n > b.size()) {
    *why = "block count exceeds index size";
    return false;
  }
  handles->clear();
  handles->reserve(n);
  for (uint64_t i = 0; i < n; i++) {
    std::string_view lk;
    uint64_t off, ln;
    if (!ReadBytes(&p, end, &lk) || !GetUvarint(&p, end, &off) || !GetUvarint(&p, end, &ln)) {
      *why = "malformed varint";
      return false;
    }
    if (off > data_end || ln > data_end - off || data_end - off - ln < 4) {
      *why = "block handle out of range";
      return false;
    }
    if (i > 0 && lk.compare(handles->back().last_key) <= 0) {
      *why = "block keys not ascending";
      return false;
    }
    handles->push_back(BlockHandle{std::string(lk), off, ln});
  }
  if (p != end) {
    *why = "trailing bytes after last block handle";
    return false;
  }
  if (sm.compare(handles->front().last_key) > 0) {
    *why = "smallest key greater than first block key";
    return false;
  }
  smallest->assign(sm);
  return true;
}

}  // namespace

Status Table::Open(const std::string& path, uint64_t num, std::shared_ptr<Table>* out) {
  int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return Status::FromErrno("open " + path, errno);
  std::shared_ptr<Table> t(new Table());
  t->fd_ = fd;
  t->num = num;
  t->path = path;
  struct stat st;
  if (fstat(fd, &st) != 0) return Status::FromErrno("stat " + path, errno);
  uint64_t size = static_cast<uint64_t>(st.st_size);
  if (size < kFooterSize) return Corrupt(path, "file smaller than footer");
  char foot[kFooterSize];
  Status s = ReadAt(fd, size - kFooterSize, kFooterSize, foot, path + ": footer");
  if (!s.ok()) return s;
  uint64_t bloom_off = GetFixed64(foot), bloom_len = GetFixed64(foot + 8);
  uint64_t index_off = GetFixed64(foot + 16), index_len = GetFixed64(foot + 24);
  uint64_t entries = GetFixed64(foot + 32);
  if (GetFixed64(foot + 40) != kTableMagic) return Corrupt(path, "bad footer magic");
  uint64_t limit = size - kFooterSize;
  if (index_len == 0 || !Fits(index_off, index_len, limit)) {
    return Corrupt(path, "index range out of bounds");
  }
  if (bloom_len == 0) {
    if (bloom_off != 0) return Corrupt(path, "bloom offset set without bloom length");
  } else if (!Fits(bloom_off, bloom_len, index_off)) {
    return Corrupt(path, "bloom range out of bounds");
  }
  if (entries == 0 || entries > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    return Corrupt(path, "invalid entry count");
  }
  uint64_t data_end = bloom_len > 0 ? bloom_off : index_off;
  std::string idx;
  s = ReadChecked(fd, path, index_off, index_len, "index block", &idx);
  if (!s.ok()) return s;
  std::string why;
  if (!DecodeIndex(idx, data_end, &t->smallest, &t->index, &why)) {
    return Corrupt(path, "index: " + why);
  }
  if (bloom_len > 0) {
    s = ReadChecked(fd, path, bloom_off, bloom_len, "bloom block", &t->bloom);
    if (!s.ok()) return s;
    t->has_bloom = true;
  }
  t->size = static_cast<int64_t>(size);
  t->largest = t->index.back().last_key;
  t->entry_count = static_cast<int64_t>(entries);
  *out = std::move(t);
  return Status::OK();
}

std::shared_ptr<Table> Table::Synthetic(uint64_t num, uint64_t seq, int tier) {
  std::shared_ptr<Table> t(new Table());
  t->num = num;
  t->seq = seq;
  t->tier = tier;
  return t;
}

Table::~Table() {
  if (fd_ >= 0) ::close(fd_);
  if (obsolete.load() && !path.empty()) (void)RemoveFile(path);
  if (retired) retired->Unlinked(num);
}

void RetiredTables::Add(uint64_t num, uint64_t seq) {
  std::lock_guard l(mu_);
  seq_by_num_[num] = seq;
}

void RetiredTables::Unlinked(uint64_t num) {
  {
    std::lock_guard l(mu_);
    seq_by_num_.erase(num);
  }
  cv_.notify_all();
}

bool RetiredTables::Contains(uint64_t num) {
  std::lock_guard l(mu_);
  return seq_by_num_.count(num) != 0;
}

bool RetiredTables::WaitDrained(uint64_t max_seq, const std::atomic<bool>& stop) {
  std::unique_lock l(mu_);
  auto drained = [&] {
    for (const auto& [num, seq] : seq_by_num_) {
      if (seq <= max_seq) return false;
    }
    return true;
  };
  cv_.wait(l, [&] { return drained() || stop.load(); });
  return drained();
}

void RetiredTables::Wake() {
  { std::lock_guard l(mu_); }
  cv_.notify_all();
}

Status Table::ReadBlock(const BlockHandle& h, std::string* buf) const {
  return ReadChecked(fd_, path, h.offset, h.length, "data block", buf);
}

Status Table::Get(std::string_view key, uint64_t h, bool use_bloom, CounterSet* c, bool* found,
                  uint8_t* kind, std::string* value) const {
  *found = false;
  if (key.compare(smallest) < 0 || key.compare(largest) > 0) return Status::OK();
  if (c != nullptr) CounterSet::Add(c->table_probes);
  bool bloom_used = use_bloom && has_bloom;
  if (bloom_used) {
    if (c != nullptr) CounterSet::Add(c->bloom_checks);
    if (!BloomMayContain(bloom, h)) {
      if (c != nullptr) CounterSet::Add(c->bloom_negatives);
      return Status::OK();
    }
  }
  auto it = std::lower_bound(index.begin(), index.end(), key,
                             [](const BlockHandle& bh, std::string_view k) {
                               return std::string_view(bh.last_key).compare(k) < 0;
                             });
  if (it == index.end()) return Status::OK();
  thread_local std::string block;
  Status s = ReadBlock(*it, &block);
  if (c != nullptr) CounterSet::Add(c->table_block_reads);
  if (!s.ok()) return s;
  const char* p = block.data();
  const char* end = p + block.size();
  DecodedEntry e;
  while (p < end) {
    if (!DecodeEntry(&p, end, &e) || e.kind == kKindPurge) {
      return Corrupt(path, "malformed entry in data block");
    }
    int cmp = e.key.compare(key);
    if (cmp == 0) {
      *found = true;
      *kind = e.kind;
      if (value != nullptr) value->assign(e.value);
      return Status::OK();
    }
    if (cmp > 0) break;
  }
  if (bloom_used && c != nullptr) CounterSet::Add(c->bloom_false_positives);
  return Status::OK();
}

namespace {

class TableIterator final : public InternalIterator {
 public:
  TableIterator(const Table* t, size_t idx) : t_(t), idx_(idx) {}

  // Fill decodes the next entry, loading following blocks as needed.
  void Fill() {
    while (pos_ == end_) {
      if (loaded_) idx_++;
      loaded_ = true;
      if (idx_ >= t_->index.size()) {
        valid_ = false;
        return;
      }
      Status s = t_->ReadBlock(t_->index[idx_], &block_);
      if (!s.ok()) {
        Fail(s);
        return;
      }
      pos_ = block_.data();
      end_ = pos_ + block_.size();
    }
    DecodedEntry e;
    if (!DecodeEntry(&pos_, end_, &e) || e.kind == kKindPurge) {
      Fail(Status::Corrupt(t_->path + ": malformed entry in data block"));
      return;
    }
    key_ = e.key;
    value_ = e.value;
    kind_ = e.kind;
    valid_ = true;
  }

  bool Valid() const override { return valid_; }
  std::string_view key() const override { return key_; }
  std::string_view value() const override { return value_; }
  uint8_t kind() const override { return kind_; }
  void Next() override {
    if (valid_) Fill();
  }
  Status status() const override { return err_; }
  Status Close() override {
    valid_ = false;
    return err_;
  }

 private:
  void Fail(const Status& s) {
    valid_ = false;
    if (err_.ok()) err_ = s;
  }

  const Table* t_;
  size_t idx_;
  bool loaded_ = false;
  std::string block_;
  const char* pos_ = nullptr;
  const char* end_ = nullptr;
  std::string_view key_, value_;
  uint8_t kind_ = 0;
  bool valid_ = false;
  Status err_;
};

}  // namespace

std::unique_ptr<InternalIterator> Table::NewIterator(std::string_view start) const {
  auto first = std::lower_bound(index.begin(), index.end(), start,
                                [](const BlockHandle& bh, std::string_view k) {
                                  return std::string_view(bh.last_key).compare(k) < 0;
                                });
  auto it = std::make_unique<TableIterator>(this, static_cast<size_t>(first - index.begin()));
  it->Fill();
  while (it->Valid() && it->key().compare(start) < 0) it->Fill();
  return it;
}

std::vector<int64_t> Version::TierCounts() const {
  std::vector<int64_t> counts;
  for (const TablePtr& t : tables) {
    if (static_cast<size_t>(t->tier) >= counts.size()) counts.resize(t->tier + 1, 0);
    counts[t->tier]++;
  }
  return counts;
}

std::vector<int64_t> Version::RunCounts() const {
  std::vector<int64_t> counts;
  std::vector<uint64_t> last_seq;  // per tier: seq of the last table counted
  for (const TablePtr& t : tables) {
    size_t tier = static_cast<size_t>(t->tier);
    if (tier >= counts.size()) {
      counts.resize(tier + 1, 0);
      last_seq.resize(tier + 1, 0);
    }
    // Tables are sorted by seq, so the tables of one run are adjacent within a tier.
    if (counts[tier] == 0 || last_seq[tier] != t->seq) {
      counts[tier]++;
      last_seq[tier] = t->seq;
    }
  }
  return counts;
}

namespace {

// RunIterator concatenates the tables of one run. Only the table being read is open.
class RunIterator final : public InternalIterator {
 public:
  RunIterator(std::vector<TablePtr> tables, std::string_view start)
      : tables_(std::move(tables)) {
    while (next_ < tables_.size() && !start.empty() && tables_[next_]->largest.compare(start) < 0) {
      next_++;
    }
    Open(start);
  }

  bool Valid() const override { return cur_ != nullptr && cur_->Valid(); }
  std::string_view key() const override { return cur_->key(); }
  std::string_view value() const override { return cur_->value(); }
  uint8_t kind() const override { return cur_->kind(); }

  void Next() override {
    if (!Valid()) return;
    cur_->Next();
    if (!cur_->Valid()) Open({});
  }

  Status status() const override { return err_; }

  Status Close() override {
    if (cur_ != nullptr) {
      Status s = cur_->Close();
      if (err_.ok()) err_ = s;
      cur_.reset();
    }
    next_ = tables_.size();
    return err_;
  }

 private:
  // Open moves to the next table that has an entry, starting at next_. It stops at the
  // end of the run or at the first error.
  void Open(std::string_view start) {
    while (err_.ok()) {
      if (cur_ != nullptr) {
        Status s = cur_->Close();
        if (!s.ok() && err_.ok()) err_ = s;
        cur_.reset();
        if (!err_.ok()) return;
      }
      if (next_ >= tables_.size()) return;
      cur_ = tables_[next_++]->NewIterator(start);
      if (cur_->Valid()) return;
      if (Status s = cur_->status(); !s.ok()) {
        err_ = s;
        return;
      }
      start = {};
    }
  }

  std::vector<TablePtr> tables_;
  size_t next_ = 0;
  std::unique_ptr<InternalIterator> cur_;
  Status err_;
};

}  // namespace

std::unique_ptr<InternalIterator> NewRunIterator(std::vector<TablePtr> tables,
                                                 std::string_view start) {
  return std::make_unique<RunIterator>(std::move(tables), start);
}

VersionPtr MakeVersion(std::vector<TablePtr> tables) {
  auto v = std::make_shared<Version>();
  v->tables = std::move(tables);
  std::stable_sort(v->tables.begin(), v->tables.end(), [](const TablePtr& a, const TablePtr& b) {
    if (a->seq != b->seq) return a->seq > b->seq;
    return a->smallest < b->smallest;
  });
  return v;
}

}  // namespace lsm
