// SSTables: immutable sorted files of entries with a bloom filter, an index and a
// footer (see docs/FORMAT.md).
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/counters.h"
#include "lsm/file.h"
#include "lsm/iterator.h"
#include "lsm/status.h"

namespace lsm {

inline constexpr size_t kFooterSize = 48;                         // six u64 LE
inline constexpr uint64_t kTableMagic = 0x544E4F4349444143ull;  // "CADICONT" little-endian

// BlockHandle is one index entry.
struct BlockHandle {
  std::string last_key;  // last key in the block
  uint64_t offset = 0;   // offset of the block bytes (excluding the trailing CRC)
  uint64_t length = 0;   // length of the block bytes (excluding the trailing CRC)
};

// TableWriter builds one SSTable file. Not safe for concurrent use.
class TableWriter {
 public:
  // Create creates path (truncating). block_size <= 0 means 4096; bloom_bits <= 0
  // means no filter.
  static Status Create(const std::string& path, int block_size, int bloom_bits,
                       std::unique_ptr<TableWriter>* out);
  ~TableWriter();  // aborts if not finished

  // Add appends one entry. Keys must be non-empty and strictly ascending. A failed Add
  // leaves the writer unchanged, except for write errors, which are sticky.
  Status Add(uint8_t kind, std::string_view key, std::string_view value);

  int64_t EntryCount() const { return count_; }

  // CurrentSize is the number of bytes the file would have if Finish added nothing:
  // blocks already written plus the open block. Compaction uses it to decide when to
  // start the next output table.
  int64_t CurrentSize() const { return static_cast<int64_t>(offset_ + block_.size()); }

  // Finish writes the bloom block, index and footer, fsyncs and closes the file and
  // stores the file size in *size. On any error the file is removed. A table with zero
  // entries is never written.
  Status Finish(int64_t* size);

  // Abort closes and removes the file. No-op after a successful Finish.
  void Abort();

 private:
  TableWriter(std::string path, std::unique_ptr<WritableFile> f, int block_size, int bloom_bits);
  Status FlushBlock();
  Status WriteChecked(std::string_view data);
  Status FinishInternal(int64_t* size);

  std::string path_;
  std::unique_ptr<WritableFile> file_;
  int block_size_;
  int bloom_bits_;
  std::string block_;
  std::vector<BlockHandle> index_;
  uint64_t offset_ = 0;
  int64_t count_ = 0;
  std::string smallest_;
  std::string last_key_;
  std::vector<uint64_t> hashes_;
  Status err_;     // sticky write error
  int state_ = 0;  // 0 open, 1 finished, 2 aborted or failed
};

// EncodeIndex encodes an index block (without its CRC).
std::string EncodeIndex(std::string_view smallest, const std::vector<BlockHandle>& handles);

// RetiredTables tracks tables that were removed from the live version but whose file is
// still open somewhere (a reader holds them). Purge waits on it, because an unlinked file
// that is still open keeps its bytes.
class RetiredTables {
 public:
  void Add(uint64_t num, uint64_t seq);
  // Unlinked is called by ~Table once it has closed the file and tried to delete it.
  void Unlinked(uint64_t num);
  bool Contains(uint64_t num);

  // WaitDrained blocks until no retired table with seq <= max_seq is left, or stop is set
  // (call Wake after setting it). Returns true if drained.
  bool WaitDrained(uint64_t max_seq, const std::atomic<bool>& stop);
  void Wake();

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  std::map<uint64_t, uint64_t> seq_by_num_;  // file number -> seq
};

// Table is an open SSTable. It keeps its file open until destroyed; if it was marked
// obsolete, the destructor also deletes the file. Tables are shared through
// shared_ptr: every version that lists a table holds a reference.
class Table {
 public:
  // Open opens and validates an SSTable file. Format or checksum failures return
  // kCorrupt.
  static Status Open(const std::string& path, uint64_t num, std::shared_ptr<Table>* out);
  ~Table();
  Table(const Table&) = delete;
  Table& operator=(const Table&) = delete;

  // Get looks up key; h is BloomHash(key). It is safe for concurrent use. found is
  // true for tombstones too. c may be null.
  Status Get(std::string_view key, uint64_t h, bool use_bloom, CounterSet* c, bool* found,
             uint8_t* kind, std::string* value) const;

  // NewIterator returns an iterator positioned at the first entry with key >= start.
  // It reads one data block at a time.
  std::unique_ptr<InternalIterator> NewIterator(std::string_view start) const;

  // Synthetic returns a table with no file behind it (used by tests of the
  // compaction picker).
  static std::shared_ptr<Table> Synthetic(uint64_t num, uint64_t seq, int tier);

  // ReadBlock reads and verifies one data block into *buf.
  Status ReadBlock(const BlockHandle& h, std::string* buf) const;

  uint64_t num = 0;
  uint64_t seq = 0;  // shadowing order (higher = newer); set by the creator
  int tier = 0;      // size tier; set by the creator
  std::string path;
  int64_t size = 0;         // file size in bytes
  std::string smallest;     // first key
  std::string largest;      // last key
  int64_t entry_count = 0;  // footer entryCount (incl. tombstones)
  std::vector<BlockHandle> index;
  std::string bloom;  // whole bloom block (bitArray|k) without CRC; empty if none
  bool has_bloom = false;
  std::atomic<bool> obsolete{false};  // delete the file when the last reference goes
  std::shared_ptr<RetiredTables> retired;  // told when the file of an obsolete table is gone

 private:
  Table() = default;
  int fd_ = -1;
};

using TablePtr = std::shared_ptr<Table>;

// Version is an immutable set of live tables sorted by seq DESCENDING (newest first),
// and by smallest key ascending among tables with the same seq.
struct Version {
  std::vector<TablePtr> tables;

  // TierCounts returns counts of tables per tier: index = tier, size = highest tier + 1.
  std::vector<int64_t> TierCounts() const;

  // RunCounts is like TierCounts but counts runs, that is, distinct seqs in a tier.
  std::vector<int64_t> RunCounts() const;
};

using VersionPtr = std::shared_ptr<const Version>;

// NewRunIterator iterates the tables of one run, which the caller lists in ascending
// key order with disjoint ranges, as one sorted stream positioned at the first entry
// with key >= start. A table is opened (and its first block read) only when the
// iteration reaches it. Tables whose largest key is below start are skipped unopened.
std::unique_ptr<InternalIterator> NewRunIterator(std::vector<TablePtr> tables,
                                                 std::string_view start);

// MakeVersion copies tables and sorts the copy by seq descending, then by smallest key
// ascending. Tables with one seq form a run (disjoint ranges), so within it this is key
// order. Equal keys and seqs keep their input order.
VersionPtr MakeVersion(std::vector<TablePtr> tables);

}  // namespace lsm
