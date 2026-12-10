// Version: an immutable snapshot of which table files exist at each level (SPEC 2: VersionSet).
// Readers and iterators hold a shared_ptr<const Version>; because a Version owns shared_ptr<FileMeta>
// for its files, a pinned Version keeps its files on disk even after compaction replaced them.
//
// Level rules: L0 files may overlap, are ordered newest first (descending file number; only flushes
// create L0 files, so file number order is sequence order). L1+ files are sorted by smallest key with
// pairwise disjoint user-key ranges.
#pragma once
#include <memory>
#include <string>
#include <vector>

#include "cache/table_cache.h"
#include "db/version_edit.h"
#include "table/internal_iterator.h"

namespace lsm {

class Version {
 public:
  explicit Version(TableCache* tc) : table_cache_(tc) {}

  enum class GetResult { kNotFound, kFound, kDeleted };
  // Searches L0 newest-first, then one candidate file per deeper level. The first hit decides.
  Status Get(const ReadOptions& ro, const LookupKey& key, std::string* value, GetResult* result, Stats* stats) const;

  // One iterator per L0 file and one concatenating iterator per non-empty deeper level.
  void AddIterators(const ReadOptions& ro, std::vector<std::unique_ptr<InternalIterator>>* out) const;

  int NumFiles(int level) const { return static_cast<int>(files_[level].size()); }
  uint64_t LevelBytes(int level) const;
  uint64_t TotalEntries() const;

  // L0 ordered by descending number; L>=1 sorted by smallest key and disjoint.
  Status CheckInvariants() const;

  std::vector<std::shared_ptr<FileMeta>> files_[kNumLevels];

 private:
  TableCache* table_cache_;
};

// Concatenating iterator over the sorted, disjoint files of one level (opens files lazily).
std::unique_ptr<InternalIterator> NewLevelIterator(const ReadOptions& ro, TableCache* tc,
                                                   std::vector<std::shared_ptr<FileMeta>> files);

}  // namespace lsm
