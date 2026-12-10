#pragma once
#include "lsm/env.h"
#include "lsm/slice.h"
#include "lsm/status.h"

namespace lsm {

// Appends framed records to a WritableFile. Does not flush: the commit-group leader calls
// file->Flush() once after all records of the group, so a group costs one write(2).
class LogWriter {
 public:
  explicit LogWriter(WritableFile* file) : file_(file) {}
  Status AddRecord(const Slice& payload);  // payload size must be 1..kMaxLogRecord
  uint64_t bytes_written() const { return bytes_; }

 private:
  WritableFile* file_;
  uint64_t bytes_ = 0;
};

}  // namespace lsm
