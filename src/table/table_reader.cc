#include "table/table_reader.h"

#include "table/bloom.h"
#include "util/crc32c.h"

namespace lsm {

Status TableReader::ReadBlockPayload(const BlockHandle& h, bool verify, std::string* payload) const {
  if (h.offset > file_size_ || h.size > file_size_ || h.offset + h.size + kBlockTrailerSize > file_size_)
    return Status::Corruption("block handle out of file");
  const size_t n = static_cast<size_t>(h.size) + kBlockTrailerSize;
  std::string buf(n, '\0');
  Slice r;
  Status s = file_->Read(h.offset, n, buf.data(), &r);
  if (!s.ok()) return s;
  s = CheckTrailer(h, r, verify);
  if (!s.ok()) return s;
  buf.resize(h.size);
  *payload = std::move(buf);
  return Status::OK();
}

Status TableReader::CheckTrailer(const BlockHandle& h, const Slice& r, bool verify) {
  if (r.size() != static_cast<size_t>(h.size) + kBlockTrailerSize) return Status::Corruption("truncated block");
  if (r[h.size] != 0) return Status::Corruption("unknown block compression type");
  if (verify) {
    uint32_t crc = crc32c::Value(r.data(), h.size + 1);
    if (crc32c::Unmask(DecodeFixed32(r.data() + h.size + 1)) != crc) return Status::Corruption("block checksum mismatch");
  }
  return Status::OK();
}

Status TableReader::Open(std::unique_ptr<RandomAccessFile> file, uint64_t file_size, uint64_t file_number,
                         BlockCache* cache, Stats* stats, std::shared_ptr<TableReader>* out) {
  if (file_size < kFooterSize) return Status::Corruption("file too short to be an sstable");
  char scratch[kFooterSize];
  Slice f;
  Status s = file->Read(file_size - kFooterSize, kFooterSize, scratch, &f);
  if (!s.ok()) return s;
  if (f.size() != kFooterSize) return Status::Corruption("short footer read");
  if (DecodeFixed64(f.data() + 48) != kTableMagic) return Status::Corruption("bad sstable magic");
  if (crc32c::Unmask(DecodeFixed32(f.data() + 44)) != crc32c::Value(f.data(), 44)) return Status::Corruption("footer checksum mismatch");
  if (DecodeFixed32(f.data() + 40) != kFormatVersion) return Status::Corruption("unsupported sstable version");

  std::shared_ptr<TableReader> t(new TableReader());
  t->file_ = std::move(file);
  t->file_number_ = file_number;
  t->file_size_ = file_size;
  t->cache_ = cache;
  t->stats_ = stats;
  t->footer_.filter = {DecodeFixed64(f.data()), DecodeFixed64(f.data() + 8)};
  t->footer_.index = {DecodeFixed64(f.data() + 16), DecodeFixed64(f.data() + 24)};
  t->footer_.num_entries = DecodeFixed64(f.data() + 32);

  t->mapped_ = t->file_->IsMapped();
  std::string payload;
  s = t->ReadBlockPayload(t->footer_.index, /*verify=*/true, &payload);
  if (!s.ok()) return s;
  s = Block::Create(std::move(payload), &t->index_);
  if (!s.ok()) return s;
  if (t->footer_.filter.size > 0) {
    s = t->ReadBlockPayload(t->footer_.filter, true, &t->filter_);
    if (!s.ok()) return s;
    if (t->filter_.size() < 2) return Status::Corruption("filter block too small");
  }
  *out = std::move(t);
  return Status::OK();
}

Status TableReader::ReadDataBlock(const BlockHandle& h, const ReadOptions& ro, std::shared_ptr<const Block>* out) const {
  if (mapped_) {  // zero-copy: the block is a view of the mapping; the page cache is the cache
    if (h.offset > file_size_ || h.size > file_size_ || h.offset + h.size + kBlockTrailerSize > file_size_)
      return Status::Corruption("block handle out of file");
    Slice r;
    std::shared_ptr<const void> keep;
    if (!file_->ReadMapped(h.offset, static_cast<size_t>(h.size) + kBlockTrailerSize, &r, &keep))
      return Status::Corruption("mapping vanished");
    Status s = CheckTrailer(h, r, ro.verify_checksums);
    if (!s.ok()) return s;
    if (stats_) Stats::Add(stats_->data_block_reads);
    return Block::CreateView(Slice(r.data(), h.size), std::move(keep), out);
  }
  if (cache_) {
    if (auto b = cache_->Lookup(file_number_, h.offset)) {
      if (stats_) Stats::Add(stats_->block_cache_hits);
      *out = std::move(b);
      return Status::OK();
    }
    if (stats_) Stats::Add(stats_->block_cache_misses);
  }
  if (stats_) Stats::Add(stats_->data_block_reads);
  std::string payload;
  Status s = ReadBlockPayload(h, ro.verify_checksums, &payload);
  if (!s.ok()) return s;
  std::shared_ptr<const Block> b;
  s = Block::Create(std::move(payload), &b);
  if (!s.ok()) return s;
  if (cache_ && ro.fill_cache) cache_->Insert(file_number_, h.offset, b, b->size());
  *out = std::move(b);
  return Status::OK();
}

// Two-level iterator: the index block picks a data block, the data block gives entries.
class TableIter : public InternalIterator {
 public:
  TableIter(std::shared_ptr<const TableReader> t, const ReadOptions& ro)
      : t_(std::move(t)), ro_(ro), index_(t_->index_->NewIterator(InternalKeyCompare)) {}
  bool Valid() const override { return status_.ok() && data_ && data_->Valid(); }
  void SeekToFirst() override {
    index_->SeekToFirst();
    OpenDataBlock();
    if (data_) data_->SeekToFirst();
    SkipEmptyForward();
  }
  void Seek(const Slice& target) override {
    index_->Seek(target);  // first block whose last key >= target
    OpenDataBlock();
    if (data_) data_->Seek(target);
    SkipEmptyForward();
  }
  void Next() override {
    data_->Next();
    SkipEmptyForward();
  }
  Slice key() const override { return data_->key(); }
  Slice value() const override { return data_->value(); }
  Status status() const override {
    if (!status_.ok()) return status_;
    if (!index_->status().ok()) return index_->status();
    return data_ ? data_->status() : Status::OK();
  }

 private:
  void OpenDataBlock() {
    data_.reset();
    if (!index_->Valid()) return;
    BlockHandle h;
    if (!h.DecodeFrom(index_->value())) {
      status_ = Status::Corruption("bad block handle in index");
      return;
    }
    std::shared_ptr<const Block> b;
    Status s = t_->ReadDataBlock(h, ro_, &b);
    if (!s.ok()) {
      status_ = s;
      return;
    }
    data_ = b->NewIterator(InternalKeyCompare);
  }
  void SkipEmptyForward() {
    while (status_.ok() && (!data_ || !data_->Valid())) {
      if (data_ && !data_->status().ok()) {
        status_ = data_->status();
        return;
      }
      if (!index_->Valid()) {
        data_.reset();
        return;
      }
      index_->Next();
      OpenDataBlock();
      if (data_) data_->SeekToFirst();
    }
  }

  std::shared_ptr<const TableReader> t_;
  ReadOptions ro_;
  std::unique_ptr<InternalIterator> index_;
  std::unique_ptr<InternalIterator> data_;
  Status status_;
};

std::unique_ptr<InternalIterator> TableReader::NewIterator(const ReadOptions& ro) const {
  return std::make_unique<TableIter>(shared_from_this(), ro);
}

Status TableReader::Get(const ReadOptions& ro, const LookupKey& key, GetResult* result, std::string* value) const {
  *result = GetResult::kNotInFile;
  const bool has_filter = !filter_.empty();
  if (has_filter) {
    if (stats_) Stats::Add(stats_->bloom_checks);
    if (!BloomMayContain(Slice(filter_), key.user_key())) {
      if (stats_) Stats::Add(stats_->bloom_negatives);
      return Status::OK();
    }
  }
  auto index = index_->NewIterator(InternalKeyCompare);
  index->Seek(key.internal_key());
  if (!index->status().ok()) return index->status();
  if (index->Valid()) {
    BlockHandle h;
    if (!h.DecodeFrom(index->value())) return Status::Corruption("bad block handle in index");
    std::shared_ptr<const Block> b;
    Status s = ReadDataBlock(h, ro, &b);
    if (!s.ok()) return s;
    auto it = b->NewIterator(InternalKeyCompare);
    it->Seek(key.internal_key());
    if (!it->status().ok()) return it->status();
    if (it->Valid()) {
      ParsedInternalKey p;
      if (!ParseInternalKey(it->key(), &p)) return Status::Corruption("bad internal key in table");
      if (p.user_key == key.user_key()) {
        if (p.type == kTypeValue) {
          *result = GetResult::kFound;
          value->assign(it->value().data(), it->value().size());
        } else {
          *result = GetResult::kDeleted;
        }
        return Status::OK();
      }
    }
  }
  if (has_filter && stats_) Stats::Add(stats_->bloom_false_positives);  // filter said maybe, key is not here
  return Status::OK();
}

Status TableReader::VerifyAll() const {
  auto index = index_->NewIterator(InternalKeyCompare);
  uint64_t n = 0;
  std::string prev;
  for (index->SeekToFirst(); index->Valid(); index->Next()) {
    BlockHandle h;
    if (!h.DecodeFrom(index->value())) return Status::Corruption("bad block handle in index");
    std::string payload;
    Status s = ReadBlockPayload(h, true, &payload);
    if (!s.ok()) return s;
    std::shared_ptr<const Block> b;
    s = Block::Create(std::move(payload), &b);
    if (!s.ok()) return s;
    auto it = b->NewIterator(InternalKeyCompare);
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      if (it->key().size() < 8 || (n > 0 && InternalKeyCompare(Slice(prev), it->key()) >= 0))
        return Status::Corruption("table keys out of order");
      prev = it->key().ToString();
      n++;
    }
    if (!it->status().ok()) return it->status();
  }
  if (!index->status().ok()) return index->status();
  if (n != footer_.num_entries) return Status::Corruption("entry count differs from footer");
  return Status::OK();
}

}  // namespace lsm
