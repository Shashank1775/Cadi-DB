#include "lsm/counters.h"

namespace lsm {

namespace {
std::atomic<unsigned> next_slot{0};
thread_local unsigned slot = next_slot.fetch_add(1, std::memory_order_relaxed);
}  // namespace

CounterSet& Counters::Local() { return shards_[slot % kShards]; }

void Counters::Sum(CounterSet* out) const {
  auto add = [](std::atomic<uint64_t>& dst, const std::atomic<uint64_t>& src) {
    dst.fetch_add(src.load(std::memory_order_relaxed), std::memory_order_relaxed);
  };
  for (const CounterSet& s : shards_) {
    add(out->gets, s.gets);
    add(out->puts, s.puts);
    add(out->deletes, s.deletes);
    add(out->batches, s.batches);
    add(out->scans, s.scans);
    add(out->write_groups, s.write_groups);
    add(out->wal_syncs, s.wal_syncs);
    add(out->wal_bytes, s.wal_bytes);
    add(out->write_stalls, s.write_stalls);
    add(out->flushes, s.flushes);
    add(out->compactions, s.compactions);
    add(out->compaction_bytes_written, s.compaction_bytes_written);
    add(out->table_probes, s.table_probes);
    add(out->bloom_checks, s.bloom_checks);
    add(out->bloom_negatives, s.bloom_negatives);
    add(out->bloom_false_positives, s.bloom_false_positives);
    add(out->table_block_reads, s.table_block_reads);
    add(out->purges, s.purges);
  }
}

}  // namespace lsm
