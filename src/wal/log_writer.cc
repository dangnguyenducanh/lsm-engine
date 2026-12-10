#include "wal/log_writer.h"

#include "util/coding.h"
#include "util/crc32c.h"
#include "wal/log_format.h"

namespace lsm {

Status LogWriter::AddRecord(const Slice& payload) {
  if (payload.empty() || payload.size() > kMaxLogRecord) return Status::InvalidArgument("log record size");
  char hdr[kLogHeaderSize];
  EncodeFixed32(hdr + 4, static_cast<uint32_t>(payload.size()));
  // The CRC covers the length too, so a corrupted length cannot silently pass as a shorter record.
  uint32_t crc = crc32c::Value(hdr + 4, 4);
  crc = crc32c::Extend(crc, payload.data(), payload.size());
  EncodeFixed32(hdr, crc32c::Mask(crc));
  Status s = file_->Append(Slice(hdr, kLogHeaderSize));
  if (s.ok()) s = file_->Append(payload);
  if (s.ok()) bytes_ += kLogHeaderSize + payload.size();
  return s;
}

}  // namespace lsm
