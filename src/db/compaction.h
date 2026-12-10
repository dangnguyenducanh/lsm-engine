// Compaction picking (SPEC 4.10). Pure functions of a Version and the options: no I/O, no locks, so
// the rules can be tested without a database. The merge itself lives in db_compaction.cc.
#pragma once
#include <memory>
#include <string>
#include <vector>

#include "db/version.h"
#include "lsm/options.h"

namespace lsm {

// One unit of background work: merge `inputs[0]` (from `level`) with `inputs[1]` (the overlapping files
// of `level + 1`) into new files of `level + 1`.
struct Compaction {
  int level = 0;
  std::shared_ptr<const Version> version;  // pins every input (and the grandparents) while we work
  std::vector<std::shared_ptr<FileMeta>> inputs[2];
  std::vector<std::shared_ptr<FileMeta>> grandparents;  // files of level + 2 overlapping the key range
  bool trivial_move = false;  // one file, nothing to merge with: re-label it as a file of level + 1
  std::string largest_input;  // largest internal key of inputs[0]; becomes the compact pointer
};

// Maximum bytes of level >= 1: level1_max_bytes * level_multiplier^(level-1).
uint64_t MaxBytesForLevel(const Options& opt, int level);

// score(0) = files / l0_compaction_trigger, score(L) = bytes / max_bytes(L). The level with the highest
// score is compacted when that score is >= 1. The last level is never an input (nothing below it).
double CompactionScore(const Options& opt, const Version& v, int* level);

// Automatic pick: the best-scoring level, or nullptr when every score is below 1. `compact_pointer[L]`
// is the largest internal key of the last compaction at level L ("" = none yet).
std::unique_ptr<Compaction> PickCompaction(const Options& opt, const std::shared_ptr<const Version>& v,
                                           const std::string compact_pointer[kNumLevels]);

// Manual pick: every file of `level` that overlaps the user-key range [begin, end] (null = unbounded),
// plus the overlapping files of level + 1. nullptr when no file overlaps.
std::unique_ptr<Compaction> PickRangeCompaction(const Options& opt, const std::shared_ptr<const Version>& v, int level,
                                                const Slice* begin, const Slice* end);

// True when no level deeper than `output_level` has a file whose key range contains `user_key`, i.e. a
// tombstone for it may be dropped (nothing older can be hiding underneath).
bool IsBaseLevelForKey(const Version& v, int output_level, const Slice& user_key);

}  // namespace lsm
