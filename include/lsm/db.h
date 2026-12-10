// Public database API. See SPEC.md section 2.1 for the contract.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "lsm/iterator.h"
#include "lsm/options.h"
#include "lsm/slice.h"
#include "lsm/status.h"
#include "lsm/write_batch.h"

namespace lsm {

// Plain snapshot of the engine's atomic counters (SPEC 4.12). num_compactions counts merges; trivial moves
// (a MANIFEST edit, no rewrite) are counted separately in trivial_moves.
struct DbStats {
  uint64_t wal_bytes = 0, sst_bytes_flush = 0, sst_bytes_compaction = 0, manifest_bytes = 0;
  uint64_t user_bytes_written = 0, puts = 0, deletes = 0, gets = 0;
  uint64_t bloom_checks = 0, bloom_negatives = 0, bloom_false_positives = 0;
  uint64_t data_block_reads = 0, block_cache_hits = 0, block_cache_misses = 0;
  uint64_t table_cache_hits = 0, table_cache_misses = 0;
  uint64_t stall_micros = 0, num_flushes = 0, num_compactions = 0, trivial_moves = 0;
  uint64_t wal_syncs = 0;
  uint64_t group_commits = 0;         // commit groups
  uint64_t group_commit_batches = 0;  // batches summed over groups (mean group size = batches / commits)
  uint64_t gets_files_touched = 0;    // table lookups summed over Gets (read amplification)
};

class DB {
 public:
  virtual ~DB() = default;  // closes cleanly: waits for bg work, does NOT flush the memtable (WAL replays it)

  static Status Open(const Options& options, const std::string& dir, std::unique_ptr<DB>* out);

  virtual Status Put(const WriteOptions&, Slice key, Slice value) = 0;
  virtual Status Delete(const WriteOptions&, Slice key) = 0;
  virtual Status Write(const WriteOptions&, WriteBatch* batch) = 0;  // atomic; stamps sequence numbers into *batch
  virtual Status Get(const ReadOptions&, Slice key, std::string* value) = 0;  // NotFound if absent or deleted
  virtual std::unique_ptr<Iterator> NewIterator(const ReadOptions&) = 0;
  // Scan = Seek(start), Next while key < end (end empty = no bound), at most `limit` entries (0 = no limit).
  virtual Status Scan(const ReadOptions&, Slice start, Slice end, size_t limit,
                      const std::function<bool(Slice, Slice)>& visit) = 0;  // visit returns false to stop

  // Test, benchmark and tool hooks.
  virtual Status FlushMemTable() = 0;                       // force flush, wait for it
  // Flushes, then compacts every level overlapping user keys [begin, end] (empty = open-ended) into the next, top
  // down, and waits. Afterwards each key of the range exists once, in the bottom level, and removable tombstones are gone.
  virtual Status CompactRange(Slice begin, Slice end) = 0;
  // false: the background thread still flushes and serves CompactRange but starts no compaction on its own. For tests and
  // experiments that need to watch the L0 stall rules at work; the default is true.
  virtual void SetAutoCompactions(bool enabled) = 0;
  virtual void WaitForBackgroundIdle() = 0;                 // no flush/compaction running or pending
  virtual std::string GetProperty(const std::string&) = 0;  // "lsm.stats", "lsm.num-files-at-level<N>", "lsm.sstables", "lsm.bg-state"
  virtual DbStats GetStats() const = 0;
  virtual Status VerifyIntegrity() = 0;  // checksum every live file, check level invariants
};

}  // namespace lsm
