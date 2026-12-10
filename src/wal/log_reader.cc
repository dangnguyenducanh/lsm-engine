#include "wal/log_reader.h"

#include <algorithm>

#include "util/coding.h"
#include "util/crc32c.h"
#include "wal/log_format.h"

namespace lsm {

bool LogReader::ReadRecord(Slice* payload) {
  if (done_) return false;
  const uint64_t remaining = data_.size() - pos_;
  if (remaining == 0) {
    done_ = true;
    return false;
  }
  auto stop = [&](LogDropReason r, bool tail) {
    done_ = true;
    reason_ = r;
    dropped_ = remaining;
    tail_ = tail;
    return false;
  };
  const char* p = data_.data() + pos_;
  if (remaining < kLogHeaderSize) return stop(LogDropReason::kTruncated, true);
  const uint32_t len = DecodeFixed32(p + 4);
  if (len == 0) {
    // A zero length is what a file extended-but-not-written looks like. All-zero rest = clean tail.
    bool all_zero = std::all_of(p, p + remaining, [](char c) { return c == 0; });
    return stop(LogDropReason::kBadLength, all_zero);
  }
  // A record that claims to run past the end of the file is a torn tail, whatever the length field says: a
  // garbage length (bytes that never landed, or a half-written header) and a payload cut short look the same.
  // Only the last record of a MANIFEST or WAL can be unsynced, so nothing valid can follow it.
  if (len > remaining - kLogHeaderSize) return stop(len > kMaxLogRecord ? LogDropReason::kBadLength : LogDropReason::kTruncated, true);
  if (len > kMaxLogRecord) return stop(LogDropReason::kBadLength, false);
  uint32_t crc = crc32c::Value(p + 4, 4);
  crc = crc32c::Extend(crc, p + kLogHeaderSize, len);
  if (crc32c::Unmask(DecodeFixed32(p)) != crc) {
    const bool last = kLogHeaderSize + len == remaining;
    return stop(LogDropReason::kBadCrc, last);
  }
  *payload = Slice(p + kLogHeaderSize, len);
  pos_ += kLogHeaderSize + len;
  return true;
}

}  // namespace lsm
