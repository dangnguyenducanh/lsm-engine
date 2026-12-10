// Atomic counters behind DbStats. Relaxed ordering: they are statistics, not synchronisation.
#pragma once
#include <atomic>
#include <cstdint>

#include "lsm/db.h"

namespace lsm {

struct Stats {
  std::atomic<uint64_t> wal_bytes{0}, sst_bytes_flush{0}, sst_bytes_compaction{0}, manifest_bytes{0};
  std::atomic<uint64_t> user_bytes_written{0}, puts{0}, deletes{0}, gets{0};
  std::atomic<uint64_t> bloom_checks{0}, bloom_negatives{0}, bloom_false_positives{0};
  std::atomic<uint64_t> data_block_reads{0}, block_cache_hits{0}, block_cache_misses{0};
  std::atomic<uint64_t> table_cache_hits{0}, table_cache_misses{0};
  std::atomic<uint64_t> stall_micros{0}, num_flushes{0}, num_compactions{0}, trivial_moves{0};
  std::atomic<uint64_t> wal_syncs{0}, group_commits{0}, group_commit_batches{0}, gets_files_touched{0};

  static void Add(std::atomic<uint64_t>& c, uint64_t n = 1) { c.fetch_add(n, std::memory_order_relaxed); }

  DbStats Snapshot() const {
    DbStats s;
#define LSM_COPY(f) s.f = f.load(std::memory_order_relaxed)
    LSM_COPY(wal_bytes); LSM_COPY(sst_bytes_flush); LSM_COPY(sst_bytes_compaction); LSM_COPY(manifest_bytes);
    LSM_COPY(user_bytes_written); LSM_COPY(puts); LSM_COPY(deletes); LSM_COPY(gets);
    LSM_COPY(bloom_checks); LSM_COPY(bloom_negatives); LSM_COPY(bloom_false_positives);
    LSM_COPY(data_block_reads); LSM_COPY(block_cache_hits); LSM_COPY(block_cache_misses);
    LSM_COPY(table_cache_hits); LSM_COPY(table_cache_misses);
    LSM_COPY(stall_micros); LSM_COPY(num_flushes); LSM_COPY(num_compactions); LSM_COPY(trivial_moves);
    LSM_COPY(wal_syncs); LSM_COPY(group_commits); LSM_COPY(group_commit_batches); LSM_COPY(gets_files_touched);
#undef LSM_COPY
    return s;
  }
};

}  // namespace lsm
