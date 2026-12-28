// Cumulative engine counters, sharded so that threads do not fight over one cache line.
#pragma once

#include <atomic>
#include <cstdint>

namespace lsm {

// CounterSet holds one copy of every counter (see Stats for their meaning).
struct alignas(64) CounterSet {
  std::atomic<uint64_t> gets{0}, puts{0}, deletes{0}, batches{0}, scans{0};
  std::atomic<uint64_t> write_groups{0}, wal_syncs{0}, wal_bytes{0}, write_stalls{0};
  std::atomic<uint64_t> flushes{0}, compactions{0}, compaction_bytes_written{0};
  std::atomic<uint64_t> table_probes{0}, bloom_checks{0}, bloom_negatives{0};
  std::atomic<uint64_t> bloom_false_positives{0}, table_block_reads{0};
  std::atomic<uint64_t> purges{0};

  static void Add(std::atomic<uint64_t>& c, uint64_t n = 1) {
    c.fetch_add(n, std::memory_order_relaxed);
  }
};

// Counters spreads increments over kShards CounterSets. Each thread sticks to one
// shard; Sum adds them up.
class Counters {
 public:
  static constexpr int kShards = 16;

  CounterSet& Local();

  // Sum returns a CounterSet whose fields are the totals over all shards.
  void Sum(CounterSet* out) const;

 private:
  CounterSet shards_[kShards];
};

}  // namespace lsm
