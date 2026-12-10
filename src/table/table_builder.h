#pragma once
#include <memory>
#include <string>

#include "lsm/env.h"
#include "lsm/status.h"
#include "table/block_builder.h"
#include "table/bloom.h"
#include "table/table_format.h"

namespace lsm {

struct TableOptions {
  size_t block_size = 4096;
  int restart_interval = 16;
  int bloom_bits_per_key = 10;  // 0 = no filter block
};

// Writes one SSTable. Entries must arrive in strictly ascending internal-key order.
// Finish() flushes the user-space buffer; the caller fdatasyncs and closes the file (the durability
// rule "fsync the file before the MANIFEST names it" lives in the caller).
class TableBuilder {
 public:
  TableBuilder(const TableOptions& opt, WritableFile* file);
  void Add(const Slice& internal_key, const Slice& value);
  Status Finish();
  void Abandon() { closed_ = true; }

  uint64_t NumEntries() const { return num_entries_; }
  uint64_t FileSize() const { return offset_; }
  const std::string& smallest() const { return smallest_; }
  const std::string& largest() const { return last_key_; }
  Status status() const { return status_; }

 private:
  void FlushDataBlock();
  BlockHandle WriteBlock(const Slice& payload);  // appends payload + trailer

  TableOptions opt_;
  WritableFile* file_;
  BlockBuilder data_;
  BlockBuilder index_;
  BloomBuilder bloom_;
  std::string smallest_, last_key_, last_user_key_;
  BlockHandle pending_handle_;  // handle of the block just written, waiting for its index entry
  bool has_pending_ = false;
  uint64_t offset_ = 0;
  uint64_t num_entries_ = 0;
  bool closed_ = false;
  Status status_;
};

}  // namespace lsm
