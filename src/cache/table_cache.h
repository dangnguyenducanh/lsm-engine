// Table cache (SPEC 4.8): LRU of open TableReaders keyed by file number, capacity max_open_files - 10.
// A reader holds the file descriptor, index block and filter, so evicting one closes the file once
// the last iterator using it is gone (shared_ptr).
#pragma once
#include <memory>
#include <string>

#include "cache/lru_cache.h"
#include "lsm/env.h"
#include "lsm/options.h"
#include "table/table_reader.h"

namespace lsm {

class TableCache {
 public:
  TableCache(Env* env, std::string dbname, size_t capacity, BlockCache* block_cache, Stats* stats, bool mmap_reads = false)
      : env_(env), dbname_(std::move(dbname)), cache_(capacity), block_cache_(block_cache), stats_(stats),
        mmap_reads_(mmap_reads) {}

  Status GetReader(uint64_t file_number, uint64_t file_size, std::shared_ptr<TableReader>* out);
  std::unique_ptr<InternalIterator> NewIterator(const ReadOptions& ro, uint64_t file_number, uint64_t file_size);
  Status Get(const ReadOptions& ro, uint64_t file_number, uint64_t file_size, const LookupKey& key,
             TableReader::GetResult* result, std::string* value);
  void Evict(uint64_t file_number) { cache_.Erase(file_number, 0); }

 private:
  Env* env_;
  std::string dbname_;
  LruCache<TableReader> cache_;
  BlockCache* block_cache_;
  Stats* stats_;
  bool mmap_reads_;
};

std::string TableFileName(const std::string& dbname, uint64_t number);

}  // namespace lsm
