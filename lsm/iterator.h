// Internal iterators: a sorted stream of entries, tombstones included.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/status.h"

namespace lsm {

// InternalIterator iterates entries (INCLUDING tombstones) in strictly ascending key
// order. Constructors position it at the first entry with key >= start (empty start =
// first entry).
//
// key()/value() stay valid until the next call to Next or Close on the same iterator;
// callers copy anything they keep. key/value/kind may only be called when Valid().
// Valid() is false at the end OR after an error; status() then returns the error (OK
// at a clean end). Close releases resources and returns the first error seen; it is
// safe to call more than once.
class InternalIterator {
 public:
  virtual ~InternalIterator() = default;
  virtual bool Valid() const = 0;
  virtual std::string_view key() const = 0;
  virtual std::string_view value() const = 0;
  virtual uint8_t kind() const = 0;
  virtual void Next() = 0;
  virtual Status status() const = 0;
  virtual Status Close() = 0;
};

// MemEntry is one memtable entry copied out by MemTable::Collect. key and value point
// into memtable memory, which lives as long as the memtable.
struct MemEntry {
  std::string_view key;
  std::string_view value;  // empty for tombstones
  uint8_t kind = 0;
};

// NewSliceIterator iterates an already ascending vector of entries.
std::unique_ptr<InternalIterator> NewSliceIterator(std::vector<MemEntry> entries);

// NewMergeIterator merges sorted children into one sorted stream. children[0] is the
// newest source; for equal keys the lowest-index child wins. Each distinct key is
// yielded once; tombstones are yielded (callers skip them). The merge iterator owns
// the children and Close closes every one of them exactly once.
std::unique_ptr<InternalIterator> NewMergeIterator(
    std::vector<std::unique_ptr<InternalIterator>> children);

}  // namespace lsm
