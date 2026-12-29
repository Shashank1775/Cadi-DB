// The memtable: an in-memory sorted map of puts and tombstones.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <set>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/iterator.h"
#include "lsm/status.h"

namespace lsm {

inline constexpr int kSkiplistMaxHeight = 12;

// Arena hands out memory that lives until the arena is destroyed. Only the memtable's
// single writer allocates from it.
class Arena {
 public:
  Arena() = default;
  Arena(const Arena&) = delete;
  Arena& operator=(const Arena&) = delete;

  char* Allocate(size_t bytes);  // 8-byte aligned
  size_t MemoryUsage() const { return usage_.load(std::memory_order_relaxed); }

 private:
  static constexpr size_t kBlockSize = 64 << 10;
  std::vector<std::unique_ptr<char[]>> blocks_;
  char* ptr_ = nullptr;
  size_t remaining_ = 0;
  std::atomic<size_t> usage_{0};
};

// MemTable is a skiplist (max height 12, branching 1/4) whose keys and values live in
// an arena. One writer (the commit leader) applies batches under an exclusive lock.
// Point lookups and iterators are lock-free: nodes are published with release
// stores and a node's value is swapped as one pointer, so readers see either the old
// or the new value of a key. Collect takes the lock shared, so a scan never observes
// part of a batch. Size accounting: len(key)+len(value)+32 per entry.
class MemTable {
 public:
  MemTable();
  MemTable(const MemTable&) = delete;
  MemTable& operator=(const MemTable&) = delete;

  // Apply inserts or overwrites every entry of one encoded batch payload. Invalid
  // payloads return kCorrupt and change nothing. A purge mark is stored as a tombstone,
  // and its key is also remembered in PurgeKeys.
  Status Apply(std::string_view payload);

  // Get looks up key (exact match). It returns true for tombstones too; *kind tells
  // them apart. For a put the value is copied into *value (if not null).
  bool Get(std::string_view key, std::string* value, uint8_t* kind) const;

  // Collect returns up to max entries with start <= key < end (empty bounds are open),
  // tombstones included, in ascending order. If more in-range entries remain,
  // *truncated is true and *next is the key of the first entry not returned.
  void Collect(std::string_view start, std::string_view end, size_t max,
               std::vector<MemEntry>* out, bool* truncated, std::string* next) const;

  // NewIterator returns an iterator positioned at the first entry with key >= start.
  // Keys and values stay valid for the life of the memtable.
  std::unique_ptr<InternalIterator> NewIterator(std::string_view start) const;

  int64_t ApproxSize() const { return size_.load(std::memory_order_relaxed); }
  int64_t Count() const { return count_.load(std::memory_order_relaxed); }
  size_t ArenaUsage() const { return arena_.MemoryUsage(); }

  // PurgeKeys are the keys of all purge marks applied to this memtable, even when a later
  // Put replaced the tombstone. Read it only once the memtable is immutable.
  const std::set<std::string>& PurgeKeys() const { return purge_keys_; }

  // The WAL file that holds this memtable's writes.
  uint64_t wal_num = 0;

  struct Node;
  struct Value;

 private:
  Node* NewNode(std::string_view key, int height, const Value* v);
  const Value* NewValue(uint8_t kind, std::string_view value);
  Node* FindGE(std::string_view key, Node** prev) const;
  int RandomHeight();

  Arena arena_;
  Node* head_;
  std::atomic<int> max_height_{1};
  uint64_t rnd_;
  std::atomic<int64_t> size_{0};
  std::atomic<int64_t> count_{0};
  std::set<std::string> purge_keys_;  // guarded by apply_mu_ while mutable
  mutable std::shared_mutex apply_mu_;
};

}  // namespace lsm
