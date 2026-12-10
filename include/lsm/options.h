#pragma once
#include <cstddef>
#include <cstdint>

namespace lsm {

class Env;

enum class SyncPolicy {
  kNever,       // write(2) per commit group, fdatasync only at WAL rotation
  kEveryWrite,  // every commit group is fdatasync'ed before any writer in it returns
  kInterval,    // a timer thread fdatasyncs the current WAL every sync_interval_ms
};

enum class CompactionPick { kRoundRobin, kMinOverlap };  // used from step 2 on

// Defaults equal LevelDB 1.23 so the comparison against it is like for like.
struct Options {
  size_t write_buffer_size = 4u << 20;
  size_t block_size = 4096;
  int block_restart_interval = 16;
  int bloom_bits_per_key = 10;  // 0 = no filter
  size_t block_cache_capacity = 8u << 20;
  int max_open_files = 1000;  // table cache holds max_open_files - 10 readers
  size_t target_file_size = 2u << 20;
  uint64_t level1_max_bytes = 10u << 20;
  int level_multiplier = 10;
  int l0_compaction_trigger = 4;
  int l0_slowdown = 8;
  int l0_stop = 12;
  SyncPolicy sync_policy = SyncPolicy::kNever;
  int sync_interval_ms = 100;
  bool strict_recovery = true;  // fail Open on a corrupt MANIFEST (not a torn tail) or a bad record in a non-last WAL
  bool create_if_missing = true;
  bool allow_trivial_move = true;                                // step 2
  CompactionPick compaction_pick = CompactionPick::kRoundRobin;  // step 2
  Env* env = nullptr;                                            // nullptr = Env::Default()
};

struct WriteOptions {
  bool sync = false;  // true: fdatasync this commit group regardless of policy
};

struct ReadOptions {
  bool verify_checksums = false;
  bool fill_cache = true;
};

}  // namespace lsm
