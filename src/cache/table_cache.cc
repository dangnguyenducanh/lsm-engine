#include "cache/table_cache.h"

#include "db/filename.h"

namespace lsm {

std::string TableFileName(const std::string& dbname, uint64_t number) { return MakeFileName(dbname, number, "sst"); }

Status TableCache::GetReader(uint64_t file_number, uint64_t file_size, std::shared_ptr<TableReader>* out) {
  if (auto r = cache_.Lookup(file_number, 0)) {
    if (stats_) Stats::Add(stats_->table_cache_hits);
    *out = std::move(r);
    return Status::OK();
  }
  if (stats_) Stats::Add(stats_->table_cache_misses);
  std::unique_ptr<RandomAccessFile> f;
  Status s = env_->NewRandomAccessFile(TableFileName(dbname_, file_number), mmap_reads_, &f);
  if (!s.ok()) return s;
  std::shared_ptr<TableReader> r;
  s = TableReader::Open(std::move(f), file_size, file_number, block_cache_, stats_, &r);
  if (!s.ok()) return s;  // failures are not cached: a later retry re-opens
  cache_.Insert(file_number, 0, r, 1);
  *out = std::move(r);
  return Status::OK();
}

std::unique_ptr<InternalIterator> TableCache::NewIterator(const ReadOptions& ro, uint64_t file_number, uint64_t file_size) {
  std::shared_ptr<TableReader> r;
  Status s = GetReader(file_number, file_size, &r);
  if (!s.ok()) return std::make_unique<EmptyIterator>(s);
  return r->NewIterator(ro);
}

Status TableCache::Get(const ReadOptions& ro, uint64_t file_number, uint64_t file_size, const LookupKey& key,
                       TableReader::GetResult* result, std::string* value) {
  std::shared_ptr<TableReader> r;
  Status s = GetReader(file_number, file_size, &r);
  if (!s.ok()) return s;
  return r->Get(ro, key, result, value);
}

}  // namespace lsm
