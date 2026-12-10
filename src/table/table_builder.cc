#include "table/table_builder.h"

#include <cassert>

#include "db/dbformat.h"
#include "util/crc32c.h"

namespace lsm {

TableBuilder::TableBuilder(const TableOptions& opt, WritableFile* file)
    : opt_(opt),
      file_(file),
      data_(opt.restart_interval),
      index_(opt.restart_interval),  // same block format as data: index keys share long prefixes too
      bloom_(opt.bloom_bits_per_key) {}

BlockHandle TableBuilder::WriteBlock(const Slice& payload) {
  BlockHandle h;
  h.offset = offset_;
  h.size = payload.size();
  char trailer[kBlockTrailerSize];
  trailer[0] = 0;  // compression_type: none
  uint32_t crc = crc32c::Value(payload.data(), payload.size());
  crc = crc32c::Extend(crc, trailer, 1);  // the CRC covers the type byte too
  EncodeFixed32(trailer + 1, crc32c::Mask(crc));
  if (status_.ok()) status_ = file_->Append(payload);
  if (status_.ok()) status_ = file_->Append(Slice(trailer, kBlockTrailerSize));
  offset_ += payload.size() + kBlockTrailerSize;
  return h;
}

void TableBuilder::Add(const Slice& ikey, const Slice& value) {
  assert(!closed_);
  assert(num_entries_ == 0 || InternalKeyCompare(Slice(last_key_), ikey) < 0);
  if (has_pending_) {
    // The index entry for the previous block is emitted lazily: it is the previous block's last key.
    std::string handle;
    pending_handle_.EncodeTo(&handle);
    index_.Add(Slice(last_key_), Slice(handle));
    has_pending_ = false;
  }
  if (num_entries_ == 0) smallest_.assign(ikey.data(), ikey.size());
  if (opt_.bloom_bits_per_key > 0) {
    Slice uk = ExtractUserKey(ikey);
    if (num_entries_ == 0 || uk != Slice(last_user_key_)) {  // one filter entry per distinct user key
      bloom_.AddKey(uk);
      last_user_key_.assign(uk.data(), uk.size());
    }
  }
  last_key_.assign(ikey.data(), ikey.size());
  data_.Add(ikey, value);
  num_entries_++;
  if (data_.CurrentSizeEstimate() >= opt_.block_size) FlushDataBlock();
}

void TableBuilder::FlushDataBlock() {
  if (data_.empty()) return;
  pending_handle_ = WriteBlock(data_.Finish());
  has_pending_ = true;
  data_.Reset();
}

Status TableBuilder::Finish() {
  assert(!closed_);
  FlushDataBlock();
  closed_ = true;
  if (has_pending_) {
    std::string handle;
    pending_handle_.EncodeTo(&handle);
    index_.Add(Slice(last_key_), Slice(handle));
    has_pending_ = false;
  }
  Footer f;
  if (opt_.bloom_bits_per_key > 0) {
    std::string filter = bloom_.Finish();
    f.filter = WriteBlock(Slice(filter));
  }
  f.index = WriteBlock(index_.Finish());
  f.num_entries = num_entries_;
  std::string foot;
  PutFixed64(&foot, f.filter.offset);
  PutFixed64(&foot, f.filter.size);
  PutFixed64(&foot, f.index.offset);
  PutFixed64(&foot, f.index.size);
  PutFixed64(&foot, f.num_entries);
  PutFixed32(&foot, kFormatVersion);
  PutFixed32(&foot, crc32c::Mask(crc32c::Value(foot.data(), foot.size())));  // CRC of the first 44 bytes
  PutFixed64(&foot, kTableMagic);
  assert(foot.size() == kFooterSize);
  if (status_.ok()) status_ = file_->Append(Slice(foot));
  offset_ += foot.size();
  if (status_.ok()) status_ = file_->Flush();
  return status_;
}

}  // namespace lsm
