#pragma once
#include <cstdint>

#include "lsm/slice.h"

namespace lsm {

enum class LogDropReason { kNone, kTruncated, kBadLength, kBadCrc };

// Reads records from an in-memory copy of a log file (WALs are bounded by the write buffer plus one
// batch; MANIFESTs are small), applying SPEC 4.4's rule: the first incomplete / zero-length /
// oversized / CRC-failing record ends the log.
class LogReader {
 public:
  explicit LogReader(Slice contents) : data_(contents) {}

  // Next payload (valid while `contents` lives). Returns false at the clean end or at the first bad
  // record; then dropped_bytes()/reason() tell which.
  bool ReadRecord(Slice* payload);

  uint64_t end_offset() const { return pos_; }  // offset after the last good record
  uint64_t dropped_bytes() const { return dropped_; }
  LogDropReason drop_reason() const { return reason_; }
  // True when whatever was dropped is a torn tail: the bad record reaches EOF (cut short, or CRC bad
  // on the very last record) or the remainder is all zeros. A bad record with good-looking bytes
  // after it is NOT a tail; it is mid-log corruption.
  bool dropped_is_tail() const { return tail_; }

 private:
  Slice data_;
  uint64_t pos_ = 0, dropped_ = 0;
  LogDropReason reason_ = LogDropReason::kNone;
  bool tail_ = false;
  bool done_ = false;
};

}  // namespace lsm
