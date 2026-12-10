#pragma once
#include <memory>
#include <string>

#include "cache/lru_cache.h"
#include "db/dbformat.h"
#include "lsm/env.h"
#include "lsm/options.h"
#include "table/block.h"
#include "table/internal_iterator.h"
#include "table/table_format.h"
#include "util/stats.h"

namespace lsm {

using BlockCache = LruCache<const Block>;

// An open SSTable: file handle + footer + index block + filter, all kept in memory. Data blocks are
// read on demand through the block cache. Immutable after Open, so it is shared freely.
class TableReader : public std::enable_shared_from_this<TableReader> {
 public:
  // The index block and filter are always checksummed here; the footer is checked by its own CRC.
  static Status Open(std::unique_ptr<RandomAccessFile> file, uint64_t file_size, uint64_t file_number,
                     BlockCache* cache, Stats* stats, std::shared_ptr<TableReader>* out);

  std::unique_ptr<InternalIterator> NewIterator(const ReadOptions& ro) const;

  enum class GetResult { kNotInFile, kFound, kDeleted };
  // Newest entry for key.user_key() with seq <= the key's snapshot, if this file has one. The Bloom
  // filter is consulted first on the user key: "absent" returns with no data-block read.
  Status Get(const ReadOptions& ro, const LookupKey& key, GetResult* result, std::string* value) const;

  // Reads and checksums every data block (no cache), and checks the entry count against the footer.
  Status VerifyAll() const;

  uint64_t num_entries() const { return footer_.num_entries; }
  uint64_t file_number() const { return file_number_; }

 private:
  friend class TableIter;
  TableReader() = default;
  // Reads `size + trailer` bytes at the handle; checks the type byte always, the CRC when verify.
  Status ReadBlockPayload(const BlockHandle& h, bool verify, std::string* payload) const;
  // Bounds check, type byte and (when verify) CRC over a block read as `size + trailer` bytes.
  static Status CheckTrailer(const BlockHandle& h, const Slice& r, bool verify);
  Status ReadDataBlock(const BlockHandle& h, const ReadOptions& ro, std::shared_ptr<const Block>* out) const;

  std::unique_ptr<RandomAccessFile> file_;
  uint64_t file_number_ = 0;
  uint64_t file_size_ = 0;
  BlockCache* cache_ = nullptr;
  Stats* stats_ = nullptr;
  bool mapped_ = false;  // data blocks are views of the file's mapping (no copy, no block cache)
  Footer footer_;
  std::shared_ptr<const Block> index_;
  std::string filter_;  // empty = no filter
};

}  // namespace lsm
